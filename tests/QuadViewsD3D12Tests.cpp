// Runs the quad-view compositor on the graphics card and on the software device, and checks every pixel
// against the same blend worked out here from QuadViews.hpp.
#define NOMINMAX
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <thread>
#include <vector>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "mods/vr/QuadViewCompositor.hpp"
#include "mods/vr/AFWPassesSetup.inl"
#include "mods/vr/CommandListHooks.hpp"
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "mods/vr/DeliveryGuard.hpp"
#include "mods/vr/HeadsetPath.hpp"
#include "mods/vr/BusyWatch.hpp"
#include "mods/vr/AutoStraight.hpp"
#pragma comment(lib, "dxguid.lib") // The names of queues.
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>

using Microsoft::WRL::ComPtr;
using namespace uevr::quad_views;
static int failures{};
#define EXPECT(c) do { if (!(c)) { ++failures; std::printf("line %d: %s\n", __LINE__, #c); } } while (0)
#define HR(c) do { const HRESULT hr_ = (c); if (FAILED(hr_)) { ++failures; std::printf("line %d: %s = %08lx\n", __LINE__, #c, (unsigned long)hr_); return; } } while (0)

// A made-up room with a post in it, drawn exactly from each place. The frame warp gets the left eye of one frame and the right
// eye of the next, and must make the left eye of that next frame.
struct Room {
    using V = std::array<double, 3>;
    double post_y = 0; // The post moves to the side.
    double lean = 0;   // Reeds that lean by where the camera is: this far to the side for one eye, and to the other for the other.
    V head{}, walk{};  // The gun: a board carried in front of the head, which moves by `walk` a frame.
    static constexpr double POST_STEP = 1.0; // Centimetres a frame.
    enum Thing { STILL, POST, GUN };
    V step(Thing thing) const { return thing == GUN ? walk : V{0, thing == POST ? POST_STEP : 0, 0}; }
    std::pair<V, double> hit(const V& from, const V& ray, Thing* thing = nullptr) const {
        if (thing != nullptr) { *thing = STILL; } // Colour, and distance along the ray (its forward part is 1).
        double best = 1e18; V colour{};
        const auto wall = [&](int axis, double at, const V& tone) {
            const double t = (at - from[axis]) / ray[axis];
            if (t > 0 && t < best) {
                best = t;
                const double u = from[(axis + 1) % 3] + ray[(axis + 1) % 3] * t, v = from[(axis + 2) % 3] + ray[(axis + 2) % 3] * t;
                const double pattern = 0.6 + 0.2 * std::sin(u * 0.05) + 0.2 * std::sin(v * 0.07 + u * 0.01);
                colour = {tone[0] * pattern, tone[1] * pattern, tone[2] * pattern};
            }
        };
        wall(0, 400, {1, 0.7, 0.5}); wall(1, 300, {0.5, 0.9, 0.6}); wall(1, -300, {0.5, 0.6, 1}); wall(2, 140, {0.8, 0.8, 0.8}); wall(2, -160, {0.6, 0.5, 0.4});
        const double t = (120 - from[0]) / ray[0], y = from[1] + ray[1] * t, z = from[2] + ray[2] * t; // The post: a flat board, 12 cm wide.
        // Thin poles near and far, as fences and door frames are.
        for (const auto& [at, side, half] : std::array<std::array<double, 3>, 5>{{{90, -45, 1}, {200, -60, 2}, {200, 40, 1}, {260, 5, 3}, {300, 90, 2}}}) {
            const double far_off = (at - from[0]) / ray[0];
            if (far_off > 0 && far_off < best && std::fabs(from[1] + ray[1] * far_off - side) < half) { best = far_off; colour = {0.1, 0.9, 0.9}; }
        }
        for (const auto& [at, side, half] : std::array<std::array<double, 3>, 3>{{{140, -25, 2}, {170, 25, 3}, {230, -10, 3}}}) {
            const double far_off = (at - from[0]) / ray[0], z_there = from[2] + ray[2] * far_off;
            if (lean != 0 && far_off > 0 && far_off < best && z_there < 25 && std::fabs(from[1] + ray[1] * far_off - side - (from[1] > head[1] ? lean : -lean)) < half) { best = far_off; colour = {0.9, 0.3, 0.7}; }
        }
        if (t > 0 && t < best && std::fabs(y - post_y) < 6 && z < 40) { best = t; colour = {0.9, 0.9 * (0.6 + 0.4 * std::sin(z * 0.2)), 0.1}; if (thing != nullptr) { *thing = POST; } }
        const double g = (head[0] + 50 - from[0]) / ray[0], gy = from[1] + ray[1] * g - head[1], gz = from[2] + ray[2] * g - head[2];
        if (g > 0 && g < best && gy > 4 && gy < 11 && gz < 1) { best = g; const double shine = (from[1] - head[1]) * 0.04; /* Metal: each eye sees another shine. */ colour = {0.35 + 0.15 * std::sin(gz * 1.1) + shine, 0.35 + shine, 0.4 + 0.2 * std::sin(gy * 2) + shine}; if (thing != nullptr) { *thing = GUN; } }
        return {colour, best};
    }
};
// both: the frame warp's other kind, with both eyes' sharp areas drawn: there nothing may come from the warp.
// ours: by UEVR's own warp, see QuadAfwWarp.hpp.
static void warp(IDXGIAdapter* adapter, const char* name, bool timing, bool both = false, bool flips = false, bool ours = false) {
    g_afw_engine.store(ours);
    const auto made_by_ours = AfwPasses::get().times();
    ComPtr<ID3D12Device> device;
    HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    ComPtr<ID3D12InfoQueue> messages; device.As(&messages);
    ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence; ComPtr<ID3D12QueryHeap> queries;
    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    HR(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 4};
    HR(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));
    const uint32_t eye = timing ? 2688 : 800, target_w = eye * 2;
    Frame frame;
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, down{D3D12_HEAP_TYPE_READBACK};
    const auto texture = [&](DXGI_FORMAT format, uint32_t w, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, eye, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
        return device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out));
    };
    ComPtr<ID3D12Resource> scene, depth, motion, upload, depth_upload, motion_upload, readback, times, right_motion;
    HR(texture(DXGI_FORMAT_R8G8B8A8_UNORM, target_w, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, scene));
    HR(texture(DXGI_FORMAT_R32_FLOAT, target_w, D3D12_RESOURCE_FLAG_NONE, depth));
    HR(texture(DXGI_FORMAT_R16G16_FLOAT, target_w, D3D12_RESOURCE_FLAG_NONE, motion));
    const UINT pitch = (target_w * 4 + 255) & ~255u;
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(pitch) * eye, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HR(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)));
    HR(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&depth_upload)));
    HR(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&motion_upload)));
    HR(device->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&right_motion)));
    ComPtr<ID3D12Resource> guide_back;
    HR(device->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&guide_back)));
    std::optional<DrawnFrame> past{};
    // Unreal's velocity: where a thing that moves was one frame ago, as the engine encodes it.
    ComPtr<ID3D12Resource> velocity, velocity_upload;
    HR(texture(VelocityTap::FORMAT, target_w, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, velocity));
    const UINT velocity_pitch = (target_w * 8 + 255) & ~255u;
    auto velocity_buffer = buffer; velocity_buffer.Width = UINT64(velocity_pitch) * eye;
    HR(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &velocity_buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&velocity_upload)));
    if (ours) { VelocityTap::get().want(device.Get(), target_w, eye); }
    HR(device->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    HR(device->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&times)));
    Compositor compositor;
    EXPECT(compositor.setup(device.Get(), scene.Get(), DXGI_FORMAT_R8G8B8A8_UNORM) && compositor.can_warp());

    constexpr double NEAR_PLANE = 10;
    Room room;
    const auto ray_of = [](const WarpView& v, double x, double y) { // x, y: 0..1 across the picture.
        const auto axes = axes_of(v.pose.rotation);
        const double a = (x * 2 - 1 - v.lens[2][0]) / v.lens[0][0], b = (1 - y * 2 - v.lens[2][1]) / v.lens[1][1];
        Room::V r{}; for (int i = 0; i < 3; ++i) { r[i] = axes[0][i] + axes[1][i] * a + axes[2][i] * b; }
        return r;
    };
    // A finished picture has smooth edges: every pixel the mean of what it covers.
    const auto smooth = [&](const WarpView& v, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
        Room::V sum{};
        const int n = timing ? 2 : 4;
        for (int i = 0; i < n * n; ++i) { const auto c = room.hit(v.pose.location, ray_of(v, (x + (i % n + 0.5) / n) / w, (y + (i / n + 0.5) / n) / h)).first; for (int k = 0; k < 3; ++k) { sum[k] += c[k] / (n * n); } }
        return sum;
    };
    UINT64 fence_value{};
    std::vector<uint8_t> shown(size_t(target_w) * eye * 4), before = shown;
    // Head, turning and walking; the eyes 6.4 cm apart and turned out by 3 degrees, as in some headsets.
    uint32_t replayed = 0, jumped = 0; // Frames gone through once more: the head is where it was then. And the first frame after such a jump.
    const auto draw = [&](uint32_t number) {
        const uint32_t step = number - replayed;
        const double t = step * 0.5;
        const std::array<double, 3> head{step * 4.1 - 14, t * 1.6, t * 0.2}, turn{t * 0.5, t * 1.0, 2.0}; // Walking forward as fast as the game does, 3.7 m/s, and a little to the side.
        const std::array<float, 2> shake{std::array{0.37f, -0.25f, 0.12f, -0.41f}[number % 4], std::array{-0.2f, 0.33f, -0.45f, 0.08f}[number % 4]};
        room.head = head; room.walk = {4.1, 0.8, 0.1}; if (number > 0) { room.post_y += Room::POST_STEP; }
        EXPECT(frame.begin(number, true, eye, eye, 40, 40, true, both) && frame.view_count() == (both ? 3u : 2u));
        frame.set_body({step * 4.1, 7, 3}); // The player walks; the head moves a little besides, and the gun with both.
        for (uint32_t e = 0; e < 2; ++e) {
            const auto axes = axes_of(turn);
            Pose pose{head, {turn[0], turn[1] + (e ? 3 : -3), turn[2]}};
            for (int i = 0; i < 3; ++i) { pose.location[i] += axes[1][i] * (e ? 3.2 : -3.2); }
            frame.set_pose(view_of(e, false), pose);
            Matrix whole{}; whole[0][0] = 0.9; whole[1][1] = 0.95; whole[2][0] = e ? -0.05 : 0.05; whole[2][1] = 0.02; whole[2][3] = 1; whole[3][2] = NEAR_PLANE;
            for (const bool inner : {false, true}) { frame.projection(view_of(e, inner), whole, {0.05f, -0.03f}); }
        }
        const auto drawn = frame.drawn();
        const auto& layout = drawn.layout;
        uint8_t *colours{}, *depths{}, *moves{};
        std::array<std::vector<std::array<float, 4>>, 2> wanted{}; for (auto& w : wanted) { w.resize(size_t(eye) * eye); } // What DLSS should be told, where it was told something else, and whether.
        uint8_t* velocities{};
        if (FAILED(velocity_upload->Map(0, nullptr, (void**)&velocities))) { ++failures; return drawn; }
        std::memset(velocities, 0, size_t(velocity_pitch) * eye);
        if (FAILED(upload->Map(0, nullptr, (void**)&colours)) || FAILED(depth_upload->Map(0, nullptr, (void**)&depths)) || FAILED(motion_upload->Map(0, nullptr, (void**)&moves))) { ++failures; return drawn; }
        const ViewSize outer{layout.outer_w * 2 / 3, layout.outer_h * 2 / 3}, inner_size{layout.view_w * 2 / 3, layout.view_h * 2 / 3};
        for (uint32_t index = 0; index < frame.view_count(); ++index) {
            const bool inner = index > 0;
            const auto& view = drawn.views[frame.view(index)];
            const auto cell = frame.rect(frame.view(index));
            const auto size = inner ? inner_size : outer;
            for (uint32_t y = 0; y < cell.h; ++y) for (uint32_t x = 0; x < cell.w; ++x) {
                const auto c = smooth(view, x, y, cell.w, cell.h);
                auto* const out = colours + size_t(y + cell.y) * pitch + size_t(x + cell.x) * 4;
                for (int i = 0; i < 3; ++i) { out[i] = uint8_t(c[i] * 255 + 0.5); }
                out[3] = 255;
            }
            for (uint32_t y = 0; index < 2 && y < size.h; ++y) for (uint32_t x = 0; x < size.w; ++x) {
                const double u = (x + 0.5 - shake[0]) / size.w, v = (y + 0.5 - shake[1]) / size.h;
                const auto ray = ray_of(view, u, v);
                Room::Thing thing{};
                const double far_off = room.hit(view.pose.location, ray, &thing).second;
                const float d = float(NEAR_PLANE / far_off);
                const auto at = size_t(y + (inner ? outer.h : 0));
                std::memcpy(depths + at * pitch + size_t(x) * 4, &d, 4);
                if (thing != Room::STILL && drawn.drawn_before[frame.view(index)]) {
                    const auto& then = drawn.before[frame.view(index)];
                    const auto axes = axes_of(then.pose.rotation); const auto step = room.step(thing);
                    std::array<double, 3> q{};
                    for (int a = 0; a < 3; ++a) { for (int i = 0; i < 3; ++i) { q[a] += (view.pose.location[i] + ray[i] * far_off - step[i] - then.pose.location[i]) * axes[a][i]; } }
                    const double off[2]{((q[1] / q[0] * then.lens[0][0] + then.lens[2][0]) * 0.5 + 0.5 - u) * -4, (0.5 - (q[2] / q[0] * then.lens[1][1] + then.lens[2][1]) * 0.5 - v) * 4};
                    const float nearer = float(double(d) - NEAR_PLANE / q[0]); uint32_t bits; std::memcpy(&bits, &nearer, 4);
                    const auto encoded = [](double o) { return uint16_t(std::clamp(std::copysign(std::sqrt(std::fabs(o)), o) * 0.499 * 0.5 * 65535 + 32767 + 0.5, 1.0, 65535.0)); };
                    const uint16_t texel[4]{encoded(off[0]), encoded(off[1]), uint16_t(bits >> 16), uint16_t(bits & 0xFFFE)};
                    std::memcpy(velocities + at * velocity_pitch + size_t(x) * 8, texel, 8);
                }
            }
            // The engine's movement: the camera since this eye was last drawn, two frames ago, the things' own of one frame.
            // As fine as the depth, or (as in the game) as the finished picture, each then the nearest thing's around.
            const auto fine = timing ? ViewSize{cell.w, cell.h} : size;
            const uint32_t begins = timing ? uint32_t(cell.y) : inner ? outer.h : 0;
            const auto since = drawn.drawn_before[frame.view(index)];
            for (uint32_t y = 0; index < 2 && since && y < fine.h; ++y) for (uint32_t x = 0; x < fine.w; ++x) {
                double u = (x + 0.5 - (timing ? 0 : shake[0])) / fine.w, v = (y + 0.5 - (timing ? 0 : shake[1])) / fine.h, far_off = 1e18;
                Room::Thing thing{};
                const auto base = ray_of(view, u, v);
                far_off = room.hit(view.pose.location, base, &thing).second;
                bool edge{};
                for (int k = 0; timing && k < 8; ++k) {
                    constexpr int ROUND[8][2]{{-1, -1}, {0, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}};
                    Room::Thing other{}; const double z = room.hit(view.pose.location, ray_of(view, u + ROUND[k][0] / double(size.w), v + ROUND[k][1] / double(size.h)), &other).second;
                    if (std::fabs(z - far_off) > far_off * 0.02) { edge = true; }
                    if (z < far_off * 0.98) { far_off = z; thing = other; }
                }
                const auto& then = drawn.before[frame.view(index)];
                const auto moved = [&](double frames) {
                    const auto axes = axes_of(then.pose.rotation); const auto step = room.step(thing);
                    std::array<double, 3> q{};
                    for (int a = 0; a < 3; ++a) { for (int i = 0; i < 3; ++i) { q[a] += (view.pose.location[i] + base[i] * far_off - step[i] * frames - then.pose.location[i]) * axes[a][i]; } }
                    return std::array{float(((q[1] / q[0] * then.lens[0][0] + then.lens[2][0]) * 0.5 + 0.5 - u) * fine.w), float((0.5 - (q[2] / q[0] * then.lens[1][1] + then.lens[2][1]) * 0.5 - v) * fine.h)};
                };
                const auto told = moved(1), right = moved(number - *since);
                const uint16_t half[2]{DirectX::PackedVector::XMConvertFloatToHalf(told[0]), DirectX::PackedVector::XMConvertFloatToHalf(told[1])};
                std::memcpy(moves + size_t(y + begins) * pitch + size_t(x) * 4, half, 4);
                wanted[inner][size_t(y + begins) * eye + x] = {right[0], right[1], thing == Room::STILL ? 0.0f : 1.0f, edge || *since + 1 == number ? 0.0f : 1.0f};
            }
        }
        upload->Unmap(0, nullptr); depth_upload->Unmap(0, nullptr); motion_upload->Unmap(0, nullptr); velocity_upload->Unmap(0, nullptr);
        const auto put = [&](ID3D12Resource* to, ID3D12Resource* from, DXGI_FORMAT format) {
            D3D12_TEXTURE_COPY_LOCATION a{to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, b{from, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            b.PlacedFootprint = {0, {format, target_w, eye, 1, pitch}};
            list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
        };
        put(scene.Get(), upload.Get(), DXGI_FORMAT_R8G8B8A8_UNORM); put(depth.Get(), depth_upload.Get(), DXGI_FORMAT_R32_FLOAT); put(motion.Get(), motion_upload.Get(), DXGI_FORMAT_R16G16_FLOAT);
        change_state(list.Get(), motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        change_state(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        change_state(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        auto& tap = DepthTap::get();
        if (ours) {
            D3D12_TEXTURE_COPY_LOCATION a{velocity.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, b{velocity_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            b.PlacedFootprint = {0, {VelocityTap::FORMAT, target_w, eye, 1, velocity_pitch}};
            list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
            change_state(list.Get(), velocity.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_RESOURCE_BARRIER finished{};
            finished.Transition = {velocity.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE};
            list->ResourceBarrier(1, &finished);
            VelocityTap::get().on_barrier(list.Get(), 1, &finished, [](ID3D12GraphicsCommandList* l, UINT n, const D3D12_RESOURCE_BARRIER* all) { l->ResourceBarrier(n, all); });
            change_state(list.Get(), velocity.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        const auto known = [&](bool inner) {
            const auto view = view_of(*drawn.eye, inner);
            return drawn.drawn_before[view] ? Movement{motion.Get(), 0, timing ? (inner ? layout.outer_h : 0) : inner ? outer.h : 0, timing ? (inner ? ViewSize{layout.view_w, layout.view_h} : ViewSize{layout.outer_w, layout.outer_h}) : inner ? inner_size : outer, {1, 1}, drawn.views[view], drawn.before[view], drawn.frame - *drawn.drawn_before[view], drawn.last_body} : Movement{};
        };
        const bool has_past = drawn.drawn_before[view_of(*drawn.eye, false)].has_value();
        const auto for_ours = [&](bool inner, bool right) { if (!ours) { return; }
            UpscalerInput in{depth.Get(), 0, inner ? outer.h : 0, inner ? inner_size : outer};
            in.inner = inner;
            tap.take_for_afw(list.Get(), in, drawn, shake, known(inner), right);
        };
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
        const bool right_outer = tap.copy(list.Get(), depth.Get(), 0, 0, outer, 0, false, shake, known(false));
        EXPECT(right_outer == has_past);
        for_ours(false, right_outer);
        const auto& centre_before = drawn.drawn_before[view_of(*drawn.eye, true)];
        const bool right_inner = tap.copy(list.Get(), depth.Get(), 0, outer.h, inner_size, layout.outer_h, true, shake, known(true));
        EXPECT(right_inner == (centre_before && drawn.frame - *centre_before > 1));
        for_ours(true, right_inner);
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 3);
        for (const bool inner : {false, true}) {
            if (!has_past || flips || (inner && both)) { continue; }
            change_state(list.Get(), tap.for_dlss(inner), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION a{right_motion.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, b{tap.for_dlss(inner), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            a.PlacedFootprint = {0, {DXGI_FORMAT_R16G16_FLOAT, target_w, eye, 1, pitch}};
            const auto mine = known(inner);
            const D3D12_BOX part{0, mine.y, 0, mine.size.w, mine.y + mine.size.h, 1};
            list->CopyTextureRegion(&a, 0, mine.y, 0, &b, &part);
            change_state(list.Get(), tap.for_dlss(inner), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        EXPECT(compositor.record(list.Get(), drawn, D3D12_RESOURCE_STATE_RENDER_TARGET, false, false, !ours));
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        const auto& guides = compositor.guides();
        EXPECT(guides.done() == (!both && !ours));
        for (const bool inner : {false, true}) {
            if (!guides.done()) { continue; }
            const auto resource = guides.motion(inner);
            change_state(list.Get(), resource, WarpGuides::REST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION a{guide_back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, b{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            a.PlacedFootprint = {0, {DXGI_FORMAT_R16G16_FLOAT, target_w, eye, 1, pitch}};
            list->CopyTextureRegion(&a, 0, inner ? guides.size(false).h : 0, 0, &b, nullptr);
            change_state(list.Get(), resource, D3D12_RESOURCE_STATE_COPY_SOURCE, WarpGuides::REST);
        }
        list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, times.Get(), 0);
        change_state(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION a{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, b{scene.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        a.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, target_w, eye, 1, pitch}};
        list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
        change_state(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        change_state(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        change_state(list.Get(), motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        EXPECT(SUCCEEDED(list->Close()));
        ID3D12CommandList* const lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fence_value); fence->SetEventOnCompletion(fence_value, nullptr);
        EXPECT(SUCCEEDED(device->GetDeviceRemovedReason()));
        allocator->Reset(); list->Reset(allocator.Get(), nullptr);
        before = shown;
        // For frame generation: where every place of BOTH eyes was one frame ago, against the room itself.
        if (uint8_t* data{}; guides.done() && !guides.first() && past && number > 1 && (jumped == 0 || number >= jumped + 2) && SUCCEEDED(guide_back->Map(0, nullptr, (void**)&data))) {
            for (const bool inner : {false, true}) for (uint32_t e = 0; e < 2; ++e) {
                const auto size = guides.size(inner);
                const auto &view = drawn.views[view_of(e, inner)], &then = past->views[view_of(e, inner)];
                const auto axes = axes_of(then.pose.rotation);
                std::array<double, 2> sum{}, bad{}, count{};
                for (uint32_t y = 2; y + 2 < size.h; y += timing ? 7 : 1) for (uint32_t x = 2; x + 2 < size.w; x += timing ? 7 : 1) {
                    const double u = (x + 0.5) / size.w, v = (y + 0.5) / size.h;
                    const auto ray = ray_of(view, u, v);
                    Room::Thing thing{};
                    const double far_off = room.hit(view.pose.location, ray, &thing).second;
                    bool edge{};
                    for (int k = 0; k < 4 && !edge; ++k) { Room::Thing other{}; const double z = room.hit(view.pose.location, ray_of(view, u + (k < 2 ? k * 4 - 2 : 0) / double(size.w), v + (k > 1 ? k * 4 - 10 : 0) / double(size.h)), &other).second; edge = other != thing || std::fabs(z - far_off) > far_off * 0.03; }
                    if (edge) { continue; }
                    const auto step = room.step(thing);
                    std::array<double, 3> q{};
                    for (int a = 0; a < 3; ++a) { for (int i = 0; i < 3; ++i) { q[a] += (view.pose.location[i] + ray[i] * far_off - step[i] - then.pose.location[i]) * axes[a][i]; } }
                    const double wx = ((q[1] / q[0] * then.lens[0][0] + then.lens[2][0]) * 0.5 + 0.5 - u) * size.w, wy = (0.5 - (q[2] / q[0] * then.lens[1][1] + then.lens[2][1]) * 0.5 - v) * size.h;
                    uint16_t half[2]; std::memcpy(half, data + size_t(y + (inner ? guides.size(false).h : 0)) * pitch + size_t(x + e * size.w) * 4, 4);
                    const double off = std::hypot(DirectX::PackedVector::XMConvertHalfToFloat(half[0]) - wx, DirectX::PackedVector::XMConvertHalfToFloat(half[1]) - wy);
                    const int own = thing != Room::STILL; sum[own] += std::min(off, 20.0); bad[own] += off > 1; ++count[own];
                }
                for (auto& c : count) { c = std::max(c, 1.0); }
                const bool made = e != *drawn.eye;
                std::printf("  %s, frame %u, movement for the bridge, %s %s view: off by %.3f texels for still things, %.3f for moving ones; by more than one: %.3f%% and %.2f%%\n", name, number, made ? "made" : "drawn", inner ? "inner" : "outer", sum[0] / count[0], sum[1] / count[1], 100 * bad[0] / count[0], 100 * bad[1] / count[1]);
            }
            guide_back->Unmap(0, nullptr);
        }
        past = drawn;
        if (uint8_t* data{}; !flips && has_past && (jumped == 0 || number >= jumped + 2) && SUCCEEDED(right_motion->Map(0, nullptr, (void**)&data))) {
            std::array<double, 2> bad{}, sum{}, count{};
            for (const auto& wanted : wanted) for (size_t i = 0; i < wanted.size(); ++i) {
                if (wanted[i][3] == 0) { continue; }
                uint16_t half[2]; std::memcpy(half, data + i / eye * pitch + i % eye * 4, 4);
                const double off = std::hypot(DirectX::PackedVector::XMConvertHalfToFloat(half[0]) - wanted[i][0], DirectX::PackedVector::XMConvertHalfToFloat(half[1]) - wanted[i][1]);
                const int own = wanted[i][2] > 0; bad[own] += off > 0.5; sum[own] += off; ++count[own];
            }
            right_motion->Unmap(0, nullptr);
            if (number == 3) { std::printf("  %s, movement for DLSS: off by %.4f texels on average for still things, %.3f for moving ones; by more than half a texel: %.4f%% and %.2f%%\n", name, sum[0] / count[0], sum[1] / count[1], 100 * bad[0] / count[0], 100 * bad[1] / count[1]); }
            // UEVR's pass takes what stands still right before a moving thing for a part of it, as it has to for the lens of a scope.
            const bool told_right = ours ? sum[0] / count[0] < 0.17 && bad[0] < count[0] * 0.03 && sum[1] / count[1] < 0.2 : sum[0] / count[0] < 0.02 && bad[0] < count[0] * 0.0005 && sum[1] / count[1] < (jumped == 0 ? 0.1 : 0.2); // Replayed frames come closer to the post than the others.
            if (!told_right) { std::printf("  frame %u: %.4f, %.4f%%, %.3f\n", number, sum[0] / count[0], 100 * bad[0] / count[0], sum[1] / count[1]); }
            EXPECT(told_right);
        }
        if (uint8_t* data{}; SUCCEEDED(readback->Map(0, nullptr, (void**)&data))) {
            for (uint32_t y = 0; y < eye; ++y) { std::memcpy(&shown[size_t(y) * target_w * 4], data + size_t(y) * pitch, size_t(target_w) * 4); }
            readback->Unmap(0, nullptr);
        }
        return drawn;
    };
    // How far a picture is from the truth in the sharp area of an eye: mean, and share of pixels clearly wrong.
    // `was`: the room when this eye was last drawn. What neither picture shows cannot be known, and is counted apart.
    Room was = room;
    WarpView last_seen{};
    const auto judge = [&](const DrawnFrame& drawn, uint32_t e, const std::vector<uint8_t>& picture, const char* what) {
        const auto visible = [&](const Room& in, const WarpView& from, const Room::V& p) {
            const auto axes = axes_of(from.pose.rotation);
            Room::V d{}; double z{};
            for (int i = 0; i < 3; ++i) { d[i] = p[i] - from.pose.location[i]; z += d[i] * axes[0][i]; }
            if (z <= 0) { return false; }
            for (auto& v : d) { v /= z; }
            return std::fabs(in.hit(from.pose.location, d).second - z) < z * 0.01 + 0.5;
        };
        size_t unknown{};
        const auto& view = drawn.views[view_of(e, true)];
        const auto& window = drawn.windows[e];
        double sum{}; size_t bad{}, count{};
        auto marked = picture;
        for (uint32_t y = window.h / 8; y < window.h * 7 / 8; ++y) for (uint32_t x = window.w / 8; x < window.w * 7 / 8; ++x) {
            const auto ray = ray_of(view, (x + 0.5) / window.w, (y + 0.5) / window.h);
            const auto far_off = room.hit(view.pose.location, ray).second;
            const auto truth = smooth(view, x, y, window.w, window.h);
            if (e != *drawn.eye) {
                Room::V p{}; for (int i = 0; i < 3; ++i) { p[i] = view.pose.location[i] + ray[i] * far_off; }
                if (!visible(room, drawn.views[view_of(e ^ 1, true)], p) && !visible(was, last_seen, p)) { ++unknown; continue; }
            }
            const auto* const got = &picture[(size_t(y + window.y) * target_w + e * eye + x + window.x) * 4];
            double off{}; for (int i = 0; i < 3; ++i) { off = std::max(off, std::fabs(truth[i] * 255 - got[i])); }
            sum += off; bad += off > 25; ++count;
            if (off > 25) { const uint8_t mark[3]{255, 0, 255}; std::memcpy(&marked[(size_t(y + window.y) * target_w + e * eye + x + window.x) * 4], mark, 3); }
        }
        std::printf("  %s, %s: mean %.2f of 255, %.3f%% clearly wrong, %.3f%% not to be known\n", name, what, sum / count, 100.0 * bad / count, 100.0 * unknown / (count + unknown));
        // QUAD_WARP_PICTURE=<file>: also what is clearly wrong, marked, in <file>.marked.
        if (const char* file = std::getenv("QUAD_WARP_PICTURE"); file != nullptr && !timing && !both && std::strcmp(what, "made eye") == 0) { if (auto* out = std::fopen((std::string(file) + ".marked").c_str(), "wb")) { std::fwrite(marked.data(), 1, marked.size(), out); std::fwrite(picture.data(), 1, picture.size(), out); std::fclose(out); } }
        return std::pair{sum / count, double(bad) / count};
    };
    // The wide view around the sharp area. It is coarser than the truth on either eye, so the made one is held against the drawn one.
    const auto around = [&](const DrawnFrame& drawn, uint32_t e) {
        const auto& view = drawn.views[view_of(e, false)];
        const auto& window = drawn.windows[e];
        double sum{}; size_t bad{}, count{};
        for (uint32_t y = eye / 16; y < eye * 15 / 16; y += 2) for (uint32_t x = eye / 16; x < eye * 15 / 16; x += 2) {
            if (x + 2 >= uint32_t(window.x) && x < window.x + window.w + 2 && y + 2 >= uint32_t(window.y) && y < window.y + window.h + 2) { continue; }
            const auto truth = smooth(view, x, y, eye, eye);
            const auto* const got = &shown[(size_t(y) * target_w + e * eye + x) * 4];
            double off{}; for (int i = 0; i < 3; ++i) { off = std::max(off, std::fabs(truth[i] * 255 - got[i])); }
            sum += off; bad += off > 25; ++count;
        }
        std::printf("  %s, around the sharp area, %s eye: mean %.2f of 255, %.3f%% clearly wrong\n", name, e == *drawn.eye ? "drawn" : "made", sum / count, 100.0 * bad / count);
        return std::pair{sum / count, double(bad) / count};
    };
    DrawnFrame drawn{};
    if (flips) { // The kind changes on the way: four frames with both sharp areas, four with one eye, two with both again.
        for (uint32_t n = 0; n < 10; ++n) {
            both = n < 4 || n >= 8;
            if (n > 0) { last_seen = drawn.views[view_of(*drawn.eye, true)]; }
            drawn = draw(n);
            if (n < 3) { continue; }
            char what[64]; std::snprintf(what, sizeof(what), "frame %u, %s", n, both ? "drawn" : n == 4 ? "made, the first" : "made");
            const auto made = judge(drawn, *drawn.eye ^ 1, shown, what);
            // UEVR's has no picture of this eye to go by at first: then the gun has the other eye's shine.
            EXPECT(both ? made.second == 0 : ours ? n == 4 || (made.first < (n == 5 ? 5.5 : 2.6) && made.second < (n == 5 ? 0.05 : 0.025)) : made.first < 2.6 && made.second < 0.015);
        }
        DepthTap::get().reset(); AfwPasses::get().reset(); VelocityTap::get().want(nullptr, 0, 0);
        return;
    }
    for (uint32_t n = 0; n < 4; ++n) { if (n == 3) { last_seen = drawn.views[view_of(*drawn.eye, true)]; } drawn = draw(n); }
    const uint32_t held = *drawn.eye ^ 1;
    { const auto wide = around(drawn, held), wide_drawn = around(drawn, held ^ 1); EXPECT(wide.first < wide_drawn.first + (ours ? 3.5 : 1.5) && wide.second < wide_drawn.second + (ours ? 0.04 : 0.03)); }
    const auto made = judge(drawn, held, shown, "made eye"), real = judge(drawn, held ^ 1, shown, "drawn eye"), old = judge(drawn, held, before, "its last picture instead");
    EXPECT(!both || (made.first < real.first + 0.05 && made.second == 0 && old.first > made.first * 2));
    EXPECT(both || real.first < 1.5 && made.first < 2.6 && made.second < (ours ? 0.017 : 0.0135) && old.first > made.first * 2);
    last_seen = drawn.views[view_of(*drawn.eye, true)];
    room.post_y += 5 - Room::POST_STEP; drawn = draw(4); // The post jumped by 5 cm since this eye was drawn.
    // QUAD_WARP_PICTURE=<file>: the made picture and the one before it, as a raw file to look at.
    if (const char* file = std::getenv("QUAD_WARP_PICTURE"); file != nullptr) { if (auto* out = std::fopen(file, "wb")) { std::fwrite(shown.data(), 1, shown.size(), out); std::fwrite(before.data(), 1, before.size(), out); std::fclose(out); std::printf("  held eye %u\n", *drawn.eye ^ 1); } }
    const auto moved = judge(drawn, *drawn.eye ^ 1, shown, "made eye, post moved"); EXPECT(moved.second < (both ? 1e-9 : 0.035)); // What is wrong are rims one pixel wide; the jump is the hardest case: no movement tells of it.
    // Reeds each eye sees elsewhere, though nothing moves: this eye's own picture has them right. Without the rule it has not.
    std::array<double, 2> reeds{};
    for (const int with : {0, 1}) {
        if (both) { break; } // Its centres are drawn, not made.
        compositor.set_tint(with - 1);
        room.lean = 2.5; room.post_y = 0; replayed = with * 4; jumped = 5 + replayed;
        for (uint32_t n = 0; n < 4; ++n) { last_seen = drawn.views[view_of(*drawn.eye, true)]; was = room; drawn = draw(5 + replayed + n); }
        reeds[with] = judge(drawn, *drawn.eye ^ 1, shown, with ? "made eye, reeds" : "made eye, reeds, without the rule").second;
    }
    compositor.set_tint(0);
    /* UEVR's has no such rule. */ EXPECT(both || ours || (reeds[1] < 0.028 && reeds[0] > reeds[1] * 1.8));
    room.lean = 0;
    if (timing) {
        UINT64 *stamps{}, frequency{};
        if (SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && SUCCEEDED(times->Map(0, nullptr, (void**)&stamps))) { std::printf("  %s: warp and composite %.3f ms, before DLSS %.3f ms\n", name, 1000.0 * double(stamps[1] - stamps[0]) / frequency, 1000.0 * double(stamps[3] - stamps[2]) / frequency); times->Unmap(0, nullptr); }
    }
    if (messages) { for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) { SIZE_T size{}; messages->GetMessage(i, nullptr, &size); std::vector<uint8_t> raw(size); auto* m = (D3D12_MESSAGE*)raw.data(); messages->GetMessage(i, m, &size); if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && m->ID != D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE) { ++failures; std::printf("  %s\n", m->pDescription); if (i > 12) { break; } } } }
    EXPECT(!ours || AfwPasses::get().times() > made_by_ours + 4); // It was this warp that made them.
    DepthTap::get().reset(); AfwPasses::get().reset(); VelocityTap::get().want(nullptr, 0, 0);
}

static void run(IDXGIAdapter* adapter, const char* name, bool timing) {
    ComPtr<ID3D12Device> device;
    HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    ComPtr<ID3D12InfoQueue> messages;
    device.As(&messages);
    ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    HR(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

    // An awkward size, so nothing is a neat half. A real one when timing.
    const auto layout = timing ? make_layout(2560, 2720, 42, 35) : make_layout(650, 530, 50, 37);
    const uint32_t width = layout.eye_w * 2, height = layout.eye_h;
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, down{D3D12_HEAP_TYPE_READBACK};
    ComPtr<ID3D12Resource> scene, upload, readback, times;
    HR(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&scene)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT place{}; UINT64 bytes{};
    device->GetCopyableFootprints(&desc, 0, 1, 0, &place, nullptr, nullptr, &bytes);
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HR(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)));
    HR(device->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    buffer.Width = 16;
    HR(device->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&times)));
    ComPtr<ID3D12QueryHeap> queries;
    const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
    HR(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));

    // Noise, so reading one texel off, or from the neighbouring view, cannot go unnoticed.
    std::mt19937 random{11};
    std::vector<uint8_t> grid(size_t(width) * height * 4);
    for (auto& v : grid) { v = uint8_t(random()); }

    Compositor compositor;
    EXPECT(compositor.setup(device.Get(), scene.Get(), DXGI_FORMAT_B8G8R8A8_UNORM) && compositor.ready_for(scene.Get()));
    const int32_t room_x = int32_t(layout.eye_w - layout.view_w), room_y = int32_t(layout.eye_h - layout.view_h);
    const auto at = [&](int32_t x, int32_t y) { return Rect{x, y, layout.view_w, layout.view_h}; };
    // The windows: both in the middle, against opposite corners, and against one edge each.
    const std::array<std::array<Rect, 2>, 3> cases{{{at(room_x / 2, room_y / 2), at(room_x / 3, room_y / 4)}, {at(0, 0), at(room_x, room_y)}, {at(0, room_y / 2), at(room_x / 2, room_y)}}};
    EXPECT(!compositor.record(list.Get(), layout, {at(-1, 0), at(0, 0)}, D3D12_RESOURCE_STATE_RENDER_TARGET));
    EXPECT(!compositor.record(list.Get(), layout, {at(0, 0), at(room_x + 1, 0)}, D3D12_RESOURCE_STATE_RENDER_TARGET));
    EXPECT(!compositor.record(list.Get(), make_layout(layout.eye_w / 2, layout.eye_h, 50), {}, D3D12_RESOURCE_STATE_RENDER_TARGET));

    // The two pictures for OFXR-Bridge, made alongside.
    EXPECT(can_split(layout) && !compositor.sheets_fit(layout) && compositor.setup_sheets(device.Get(), layout) && compositor.sheets_fit(layout));
    std::array<ComPtr<ID3D12Resource>, 2> sheet_back; std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> sheet_place{};
    for (const bool inner : {false, true}) {
        const auto d = compositor.sheet(inner)->GetDesc(); UINT64 bytes{};
        device->GetCopyableFootprints(&d, 0, 1, 0, &sheet_place[inner], nullptr, nullptr, &bytes);
        const D3D12_HEAP_PROPERTIES back{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC flat{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        HR(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &flat, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&sheet_back[inner])));
    }
    UINT64 fence_value{};
    // UEVR may hold the target in either of these states. Presented twice, the picture must not change.
    for (const int times_presented : {1, 2}) for (const auto state : {D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}) for (const auto& windows : cases) {
        uint8_t* data{};
        HR(upload->Map(0, nullptr, reinterpret_cast<void**>(&data)));
        for (uint32_t y = 0; y < height; ++y) { std::memcpy(data + place.Offset + size_t(y) * place.Footprint.RowPitch, &grid[size_t(y) * width * 4], width * 4); }
        upload->Unmap(0, nullptr);
        const auto barrier = [&](D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            D3D12_RESOURCE_BARRIER r{}; r.Transition = {scene.Get(), 0, a, b}; list->ResourceBarrier(1, &r);
        };
        D3D12_TEXTURE_COPY_LOCATION texture{scene.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = to.PlacedFootprint = place;
        list->CopyTextureRegion(&texture, 0, 0, 0, &from, nullptr);
        barrier(D3D12_RESOURCE_STATE_COPY_DEST, state);
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        for (int n = 1; n < times_presented; ++n) { EXPECT(compositor.record(list.Get(), DrawnFrame{0, layout, windows}, state, true)); }
        if (times_presented > 1) { list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0); }
        EXPECT(compositor.record(list.Get(), DrawnFrame{0, layout, times_presented > 1 ? cases[0] : windows}, state, true));
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, times.Get(), 0);
        barrier(state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&to, 0, 0, 0, &texture, nullptr);
        barrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        for (const bool inner : {false, true}) {
            D3D12_RESOURCE_BARRIER r{}; r.Transition = {compositor.sheet(inner), 0, Compositor::SHEET_STATE, D3D12_RESOURCE_STATE_COPY_SOURCE}; list->ResourceBarrier(1, &r);
            D3D12_TEXTURE_COPY_LOCATION a{sheet_back[inner].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, b{compositor.sheet(inner), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            a.PlacedFootprint = sheet_place[inner];
            list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
            std::swap(r.Transition.StateBefore, r.Transition.StateAfter); list->ResourceBarrier(1, &r);
        }
        HR(list->Close());
        ID3D12CommandList* const lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        HR(queue->Signal(fence.Get(), ++fence_value));
        HR(fence->SetEventOnCompletion(fence_value, nullptr));
        HR(device->GetDeviceRemovedReason());
        HR(allocator->Reset());
        HR(list->Reset(allocator.Get(), nullptr));

        HR(readback->Map(0, nullptr, reinterpret_cast<void**>(&data)));
        const auto texel = [&](int x, int y, int c) { return float(grid[(size_t(y) * width + x) * 4 + c]); };
        long long wrong = 0; float worst = 0;
        for (uint32_t x = 0; x < 4; ++x) { const auto* const m = data + place.Offset + x * 4; EXPECT(x & 1 ? m[0] == 0 && m[1] == 255 && m[2] == 0 : m[0] == 255 && m[1] == 0 && m[2] == 255); }
        for (uint32_t y = 0; y < height; ++y) for (uint32_t x = y == 0 ? 4 : 0; x < width; ++x) {
            const uint32_t eye = x >= layout.eye_w;
            const Point p{x - eye * layout.eye_w + 0.5f, y + 0.5f};
            const auto outer = layout.rect(view_of(eye, false)), inner = layout.rect(view_of(eye, true));
            const float u = std::clamp(p.x * layout.outer_w / layout.eye_w, 0.5f, layout.outer_w - 0.5f) - 0.5f, v = std::clamp(p.y * layout.outer_h / layout.eye_h, 0.5f, layout.outer_h - 0.5f) - 0.5f;
            const int x0 = int(u), y0 = int(v);
            const auto curve = [](float f) { return std::array<float, 4>{f * (-0.5f + f * (1 - 0.5f * f)), 1 + f * f * (-2.5f + 1.5f * f), f * (0.5f + f * (2 - 1.5f * f)), f * f * (-0.5f + 0.5f * f)}; };
            const auto wx = curve(u - x0), wy = curve(v - y0);
            const float weight = inner_weight(p, windows[eye], layout.eye_w, layout.eye_h);
            for (int c = 0; c < 4; ++c) {
                const auto near_to = [&](int dx, int dy) { return texel(outer.x + std::clamp(x0 + dx, 0, int(outer.w) - 1), outer.y + std::clamp(y0 + dy, 0, int(outer.h) - 1), c); };
                float want = 0;
                for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i) { want += wx[i] * wy[j] * near_to(i - 1, j - 1); }
                want = std::clamp(want, std::min({near_to(0, 0), near_to(1, 0), near_to(0, 1), near_to(1, 1)}), std::max({near_to(0, 0), near_to(1, 0), near_to(0, 1), near_to(1, 1)}));
                if (weight > 0) { want = std::lerp(want, texel(inner.x + int(p.x) - windows[eye].x, inner.y + int(p.y) - windows[eye].y, c), weight); }
                const float error = std::fabs(want - data[place.Offset + size_t(y) * place.Footprint.RowPitch + x * 4 + c]);
                worst = std::max(worst, error);
                wrong += error > 3.0f; // The card filters with 8-bit fractions: on noise worth up to 1 step, times 1.6 for the weights of this filter, plus rounding.
            }
        }
        readback->Unmap(0, nullptr);
        EXPECT(wrong == 0);
        if (wrong) { std::printf("  %s: %lld wrong, worst %.2f of 255\n", name, wrong, worst); }
        for (const bool inner : {false, true}) {
            HR(sheet_back[inner]->Map(0, nullptr, reinterpret_cast<void**>(&data)));
            const uint32_t w = inner ? layout.view_w : layout.outer_w, h = inner ? layout.view_h : layout.outer_h;
            long long off = 0;
            for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w * 2; ++x) {
                const uint32_t eye = x / w, px = x % w;
                const auto cell = layout.rect(view_of(eye, inner));
                const auto* const got = data + sheet_place[inner].Offset + size_t(y) * sheet_place[inner].Footprint.RowPitch + x * 4;
                for (int c = 0; c < 3; ++c) { off += got[c] != uint8_t(texel(cell.x + int(px), cell.y + int(y), c)); }
                const float alpha = inner ? inner_weight({windows[eye].x + px + 0.5f, windows[eye].y + y + 0.5f}, windows[eye], layout.eye_w, layout.eye_h) * 255 : 255.0f;
                off += std::fabs(got[3] - alpha) > 1.0f;
            }
            sheet_back[inner]->Unmap(0, nullptr);
            EXPECT(off == 0);
        }
    }
    UINT64 *stamps{}, frequency{};
    if (timing && SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && SUCCEEDED(times->Map(0, nullptr, reinterpret_cast<void**>(&stamps)))) {
        std::printf("%s: %ux%u composited in %.3f ms\n", name, width, height, double(stamps[1] - stamps[0]) * 1000 / double(frequency));
        times->Unmap(0, nullptr);
    }
    HR(list->Close());
    const UINT64 count = messages ? messages->GetNumStoredMessages() : 0;
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T size{};
        messages->GetMessage(i, nullptr, &size);
        std::vector<uint8_t> storage(size);
        auto* const message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (SUCCEEDED(messages->GetMessage(i, message, &size)) && message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) { ++failures; std::printf("%s: %s\n", name, message->pDescription); }
    }
    std::printf("%s: done, debug layer %s\n", name, messages ? "on" : "not installed");
}

// The counters must see each kind of call once, in the right view, on two threads, and pass everything on.
static void run_counters(IDXGIAdapter* adapter) {
    ComPtr<ID3D12Device> device;
    HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    ComPtr<ID3D12InfoQueue> messages;
    device.As(&messages);
    ComPtr<ID3D12RootSignature> root; ComPtr<ID3DBlob> blob;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{};
    HR(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
    HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    const D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
    const D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument};
    ComPtr<ID3D12CommandSignature> signature;
    HR(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)));

    auto& hooks = CommandListHooks::get();
    auto& counters = hooks.counters();
    ComPtr<ID3D12CommandAllocator> allocators[2]; ComPtr<ID3D12GraphicsCommandList> lists[2]; ComPtr<ID3D12GraphicsCommandList6> new_lists[2];
    for (int i = 0; i < 2; ++i) {
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
        HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr, IID_PPV_ARGS(&lists[i])));
        HR(lists[i].As(&new_lists[i]));
    }
    hooks.keep_lists_off_copy_engine();
    void* const before = (*reinterpret_cast<void***>(lists[0].Get()))[12];
    EXPECT(hooks.install(device.Get()) && hooks.install(device.Get()) && hooks.complete());
    EXPECT((*reinterpret_cast<void***>(lists[0].Get()))[12] != before);
    const auto draw_views = [&](int t) {
        auto* list = lists[t].Get();
        for (int v = 0; v < 4; ++v) {
            const D3D12_VIEWPORT port{float(v % 2 * 640), float(v / 2 * 360 - (v == 3 ? 500 : 0)), 640, 360, 0, 1};
            list->RSSetViewports(1, &port);
            for (int i = 0; i <= v; ++i) { list->DrawInstanced(0, 0, 0, 0); list->DrawIndexedInstanced(0, 0, 0, 0, 0); }
            new_lists[t]->DispatchMesh(0, 0, 0);
        }
    };
    draw_views(0); // Hooked but off.
    EXPECT(counters.take().views.empty());
    counters.set_enabled(true);
    lists[0]->DrawInstanced(0, 0, 0, 0); // No viewport seen yet.
    std::thread other{[&] { for (int i = 0; i < 100; ++i) { draw_views(1); } }};
    for (int i = 0; i < 100; ++i) { draw_views(0); }
    other.join();
    EXPECT(counters.end_frame() == 1);
    const auto report = counters.take();
    EXPECT(report.frames == 1 && report.unassigned == 1 && report.views.size() == 4);
    for (size_t i = 0; i < report.views.size(); ++i) { // Busiest first, so views 3, 2, 1, 0.
        const auto& v = report.views[i]; const int n = 3 - int(i);
        EXPECT(v.x == n % 2 * 640 && v.y == n / 2 * 360 - (n == 3 ? 500 : 0) && v.w == 640 && v.h == 360);
        EXPECT(v.draws == uint64_t(400 * (n + 1)) && v.mesh == 200 && v.indirect == 0);
    }
    EXPECT(counters.take().views.empty());

    // Indirect calls: one with no commands in it.
    ComPtr<ID3D12Resource> arguments;
    const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HR(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&arguments)));
    const D3D12_VIEWPORT port{0, 0, 64, 32, 0, 1};
    lists[0]->RSSetViewports(1, &port);
    lists[0]->ExecuteIndirect(signature.Get(), 0, arguments.Get(), 0, nullptr, 0);
    const auto indirect = counters.take();
    EXPECT(indirect.views.size() == 1 && indirect.views[0].indirect == 1 && indirect.views[0].total() == 1);
    counters.set_enabled(false);

    // What one counted draw costs.
    const auto time = [&] {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 200000; ++i) { lists[1]->DrawInstanced(0, 0, 0, 0); }
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / 200000;
    };
    const double off = time();
    counters.set_enabled(true);
    const double on = time();
    counters.set_enabled(false);
    EXPECT(SUCCEEDED(lists[0]->Close()) && SUCCEEDED(lists[1]->Close()) && hooks.kept_off() == 2);
    HR(allocators[1]->Reset()); HR(lists[1]->Reset(allocators[1].Get(), nullptr));
    hooks.uninstall();
    EXPECT((*reinterpret_cast<void***>(lists[0].Get()))[12] == before);
    std::printf("draw counters: a draw call takes %.0f ns not hooked, %.0f ns hooked, %.0f ns counted\n", time(), off, on);
}

// Depth, main and sky pass of four views: once drawn view by view, once with the inner views paired, once with all four in
// one group. Every texel must match
// to the bit. The main pass draws only where depth is exactly equal, as the engine does for cut-out materials.
// The way past OFXR-Bridge. A stand-in for SteamVR that takes one owner of the frame loop and nothing out of order, the bridge's thread
// asking it for frames all the time, and a game whose way changes again and again.
namespace way {
struct Runtime { // Rate 5 ms, so that many changes fit into the test.
    std::mutex m; std::condition_variable changed; int waited{}, begun{}; int wrong{}; uint64_t shown{}, shown_straight{}, empty{}; XrTime last{};
    std::chrono::steady_clock::time_point next{std::chrono::steady_clock::now()};
    static constexpr auto STEP = std::chrono::milliseconds(5);
    XrResult wait(XrFrameState* s) {
        { std::unique_lock l{m}; if (!changed.wait_for(l, std::chrono::seconds(2), [&] { return waited == 0; })) { ++wrong; } ++waited; next = std::max(next + STEP, std::chrono::steady_clock::now()); s->predictedDisplayTime = last = std::max<XrTime>(last + 1, next.time_since_epoch().count()); s->predictedDisplayPeriod = 5'000'000; s->shouldRender = 1; }
        std::this_thread::sleep_until(next); return XR_SUCCESS;
    }
    XrResult begin() { std::scoped_lock l{m}; if (waited != 1) { ++wrong; } waited = 0; if (begun) { ++wrong; } begun = 1; changed.notify_all(); return XR_SUCCESS; }
    XrResult end(const XrFrameEndInfo* i, bool straight) { std::scoped_lock l{m}; if (!begun) { ++wrong; } begun = 0; ++shown; shown_straight += straight; empty += i->layerCount == 0; return XR_SUCCESS; }
} steamvr;
struct Swap { int next{}, held{-1}, filled{-1}; }; // Three images each. The bridge's handles are below 100, SteamVR's from 100 on.
static std::map<uint64_t, Swap> chains; static std::mutex chains_mutex; static std::atomic<int> wrong{}, writes_before{}, writes_after{}; static uint64_t made_bridge{1}, made_steamvr{100};
static std::atomic<bool> wanted{}, stop{}, refuses{}; static std::atomic<uint64_t> to_bridge{};
static XrSwapchain h(uint64_t v) { return (XrSwapchain)v; }
template <int BASE> static XrResult XRAPI_PTR create(XrSession, const XrSwapchainCreateInfo*, XrSwapchain* o) { if (BASE && refuses) { return XR_ERROR_LIMIT_REACHED; } std::scoped_lock l{chains_mutex}; const auto n = BASE ? made_steamvr++ : made_bridge++; chains[n]; *o = h(n); return XR_SUCCESS; }
template <int BASE> static uint64_t mine(XrSwapchain c) { const auto n = (uint64_t)c; if ((n >= 100) != (BASE != 0) || !chains.contains(n)) { ++wrong; } return n; }
template <int BASE> static XrResult XRAPI_PTR destroy(XrSwapchain c) { std::scoped_lock l{chains_mutex}; chains.erase(mine<BASE>(c)); return XR_SUCCESS; }
template <int BASE> static XrResult XRAPI_PTR images(XrSwapchain c, uint32_t cap, uint32_t* n, XrSwapchainImageBaseHeader* o) { std::scoped_lock l{chains_mutex}; const auto k = mine<BASE>(c); *n = 3; for (uint32_t i = 0; cap && i < 3; ++i) { ((XrSwapchainImageD3D12KHR*)o)[i].texture = (ID3D12Resource*)(k * 10 + i); } return XR_SUCCESS; }
template <int BASE> static XrResult XRAPI_PTR acquire(XrSwapchain c, const XrSwapchainImageAcquireInfo*, uint32_t* i) { std::scoped_lock l{chains_mutex}; auto& s = chains[mine<BASE>(c)]; if (s.held >= 0) { ++wrong; } *i = s.held = s.next; s.next = (s.next + 1) % 3; return XR_SUCCESS; }
template <int BASE> static XrResult XRAPI_PTR wait_image(XrSwapchain c, const XrSwapchainImageWaitInfo*) { std::scoped_lock l{chains_mutex}; wrong += chains[mine<BASE>(c)].held < 0; return XR_SUCCESS; }
template <int BASE> static XrResult XRAPI_PTR release(XrSwapchain c, const XrSwapchainImageReleaseInfo*) { std::scoped_lock l{chains_mutex}; auto& s = chains[mine<BASE>(c)]; wrong += s.held < 0; s.filled = s.held; s.held = -1; return XR_SUCCESS; }
static void check_layers(const XrFrameEndInfo* i, bool straight) {
    std::scoped_lock l{chains_mutex};
    for (uint32_t k = 0; k < i->layerCount; ++k) {
        const auto good = [&](XrSwapchain c) { const auto n = (uint64_t)c; return (n >= 100) == straight && chains.contains(n) && chains[n].filled >= 0; };
        if (i->layers[k]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) { const auto* p = (const XrCompositionLayerProjection*)i->layers[k]; for (uint32_t v = 0; v < p->viewCount; ++v) { wrong += !good(p->views[v].subImage.swapchain); const auto* d = (const XrCompositionLayerDepthInfoKHR*)p->views[v].next; wrong += d == nullptr || !good(d->subImage.swapchain); } }
        else { wrong += !good(((const XrCompositionLayerQuad*)i->layers[k])->subImage.swapchain); }
    }
}
}
// Auto with 1x: a game that needs `work_ms` a frame, on a headset of 11.1 ms, for `seconds`. Straight it is shown at the next step it is ready for.
static void run_auto() {
    using uevr::quad_views::AutoStraight;
    constexpr double STEP = 11.1111;
    struct Game {
        AutoStraight rate{}; double now{}; int turns{};
        double play(double seconds, double work_ms, double shaky = 0.0) { // Returns the share of the time spent straight.
            std::mt19937 dice{3}; double straight{}; const double until = now + seconds;
            while (now < until) {
                const double work = work_ms + shaky * double(dice() % 1000) / 1000.0, grid = rate.straight() ? STEP : STEP * 2.0;
                const double took = std::max(grid, rate.straight() ? work : std::ceil(work / STEP) * STEP);
                now += took / 1000.0; straight += rate.straight() ? took / 1000.0 : 0.0;
                turns += rate.frame(now, took - work, STEP);
            }
            return straight / seconds;
        }
    };
    Game easy; const double a = easy.play(60, 8.0, 1.5); EXPECT(a > 0.999 && easy.turns == 0);                                  // Holds 90: never a generated frame.
    Game hard; const double b = hard.play(60, 15.0, 2.0); EXPECT(b < 0.05 && hard.turns == 1);                                  // Can not: generates, and stays with it.
    Game town; town.play(20, 8.0); town.play(20, 15.0); EXPECT(!town.rate.straight()); const double c = town.play(20, 8.0); EXPECT(c > 0.85 && town.rate.straight() && town.turns == 2); // There and back within 3 s.
    Game loads; loads.play(5, 8.0); for (int i = 0; i < 20; ++i) { loads.now += 0.4; loads.turns += loads.rate.frame(loads.now, 0.0, STEP); } loads.play(5, 8.0); EXPECT(loads.turns == 0); // Loading is no reason.
    loads.now += 1.5; loads.turns += loads.rate.frame(loads.now, 0.0, STEP); loads.play(14.0, 14.0); loads.play(5, 8.0); EXPECT(loads.turns == 0); // Nor are the slow seconds after it.
    loads.play(10, 15.0); EXPECT(loads.turns == 1 && !loads.rate.straight()); // Being slow later is.
    // It looks as if it had room but never holds: tried less and less often.
    Game lies; int tries{}; double held{};
    while (lies.now < 200) { const bool s = lies.rate.straight(); const double took = s ? 14.0 : 22.2222; lies.now += took / 1000.0; held += s ? took / 1000.0 : 0.0; if (lies.rate.frame(lies.now, s ? 0.0 : 14.0, STEP) && lies.rate.straight()) { ++tries; } }
    EXPECT(tries >= 5 && tries <= 10 && held < 25.0);
    std::printf("way past the bridge, Auto: straight %.0f%% of the time at 90, %.1f%% when too slow, back %.1f s after it got easy, %d tries in 200 s when it can not\n", a * 100, b * 100, (1 - c) * 20, tries);
}

static void run_way() {
    run_auto();
    using namespace way; using uevr::headset_path::Path;
    Path path; Path::Setup s;
    s.bridged = {&create<0>, &destroy<0>, &images<0>, &acquire<0>, &wait_image<0>, &release<0>,
        [](XrSession, const XrFrameWaitInfo*, XrFrameState* o) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); o->predictedDisplayTime = 1; o->predictedDisplayPeriod = 5'000'000; return XR_SUCCESS; },
        [](XrSession, const XrFrameBeginInfo*) { return XR_SUCCESS; },
        [&](XrSession, const XrFrameEndInfo* i) {
            if (i->type != XR_TYPE_FRAME_END_INFO) { EXPECT(path.straight() && i->layerCount == 0 && path.bridge_end()); return XR_ERROR_VALIDATION_FAILURE; } // Never on to SteamVR.
            check_layers(i, false); ++to_bridge; return XR_SUCCESS;
        }};
    s.straight = {&create<1>, &destroy<1>, &images<1>, &acquire<1>, &wait_image<1>, &release<1>,
        [](XrSession, const XrFrameWaitInfo*, XrFrameState* o) { return steamvr.wait(o); }, [](XrSession, const XrFrameBeginInfo*) { return steamvr.begin(); },
        [](XrSession, const XrFrameEndInfo* i) { check_layers(i, true); return steamvr.end(i, true); }};
    s.wanted = [] { return wanted.load(); }; s.usable = [] { return true; };
    s.before_write = [] { ++writes_before; }; s.after_write = [] { ++writes_after; };
    s.image_size = sizeof(XrSwapchainImageD3D12KHR); s.image_type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
    path.setup(s);
    std::thread bridge{[&] { // Now and then it begins a frame while the next wait already runs, as the real one does.
        std::mt19937 dice{7}; uint64_t answered{}; XrTime before{};
        const auto wait = [&] { XrFrameState f{XR_TYPE_FRAME_STATE}; if (!path.bridge_wait(&f)) { steamvr.wait(&f); } else { ++answered; } EXPECT(f.predictedDisplayTime > before); before = f.predictedDisplayTime; };
        const auto begin = [&] { if (!path.bridge_begin()) { steamvr.begin(); } };
        const auto end = [&] { XrFrameEndInfo e{XR_TYPE_FRAME_END_INFO}; if (!path.bridge_end()) { steamvr.end(&e, false); path.bridge_ended(); } };
        wait();
        while (!stop) {
            begin();
            if (dice() % 2) { std::thread next{wait}; std::this_thread::sleep_for(std::chrono::microseconds(dice() % 3000)); end(); next.join(); }
            else { std::this_thread::sleep_for(std::chrono::microseconds(dice() % 3000)); end(); wait(); }
        }
        EXPECT(answered > 100);
    }};
    std::array<XrSwapchain, 3> eyes{}; // Colour, depth, a menu that is drawn only now and then.
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    std::array<std::vector<XrSwapchainImageD3D12KHR>, 3> textures;
    const auto make = [&](int i) {
        EXPECT(path.create({}, &info, &eyes[i]) == XR_SUCCESS); uint32_t n{}; path.images(eyes[i], 0, &n, nullptr); EXPECT(n == 6);
        textures[i].assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR}); EXPECT(path.images(eyes[i], n, &n, (XrSwapchainImageBaseHeader*)textures[i].data()) == XR_SUCCESS && n == 6);
        for (int k = 0; k < 6; ++k) { EXPECT(((uint64_t)textures[i][k].texture >= 1000) == (k >= 3)); }
    };
    for (int i = 0; i < 3; ++i) { make(i); }
    { // Only the bridge's: no twin. Refused by SteamVR: through the bridge for as long as it lives, not for good.
        const auto before = made_steamvr; XrSwapchain one{}; uint32_t n{};
        { const uevr::headset_path::OnlyBridge no_twin{}; EXPECT(path.create({}, &info, &one) == XR_SUCCESS); }
        path.images(one, 0, &n, nullptr); EXPECT(n == 3 && made_steamvr == before && path.possible()); path.destroy(one);
        refuses = true; EXPECT(path.create({}, &info, &one) == XR_SUCCESS); refuses = false;
        path.images(one, 0, &n, nullptr); EXPECT(n == 3 && !path.possible()); path.destroy(one); EXPECT(path.possible());
    }
    uint64_t frames[2]{}, held_up{}; double longest_change{}; bool was{};
    for (int n = 0; n < 1600; ++n) {
        if (n % 40 == 0) { wanted = !wanted; }
        if (n == 805) { path.destroy(eyes[2]); make(2); }
        XrFrameState f{XR_TYPE_FRAME_STATE}; const auto from = std::chrono::steady_clock::now();
        path.wait_frame({}, nullptr, &f);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        const bool straight = path.straight(); ++frames[straight]; if (straight != was) { longest_change = std::max(longest_change, ms); was = straight; } else { held_up += ms > 40; }
        path.begin_frame({}, nullptr);
        for (int i = 0; i < 3; ++i) {
            if (i == 2 && n % 40 < 10) { continue; }
            uint32_t at{}; path.acquire(eyes[i], nullptr, &at); EXPECT((at >= 3) == straight); path.wait_image(eyes[i], nullptr); path.release(eyes[i], nullptr);
        }
        XrCompositionLayerDepthInfoKHR depth{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR}; depth.subImage.swapchain = eyes[1];
        XrCompositionLayerProjectionView v[2]{{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, &depth}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, &depth}}; for (auto& e : v) { e.subImage.swapchain = eyes[0]; }
        XrCompositionLayerProjection p{XR_TYPE_COMPOSITION_LAYER_PROJECTION}; p.viewCount = 2; p.views = v;
        XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD}; q.subImage.swapchain = eyes[2];
        const XrCompositionLayerBaseHeader* layers[]{(XrCompositionLayerBaseHeader*)&p, (XrCompositionLayerBaseHeader*)&q};
        XrFrameEndInfo e{XR_TYPE_FRAME_END_INFO}; e.layers = layers; e.layerCount = straight || (n % 40 >= 10 && n > 45) || n > 60 && n < 800 ? 2 : 1;
        path.end_frame({}, &e);
        EXPECT(v[0].subImage.swapchain == eyes[0] && depth.subImage.swapchain == eyes[1]);
    }
    wanted = false; { XrFrameState f{XR_TYPE_FRAME_STATE}; path.wait_frame({}, nullptr, &f); } stop = true; bridge.join();
    EXPECT(path.knocks() >= 5 && path.knocks() <= 40 && steamvr.wrong == 0 && wrong == 0 && frames[0] > 500 && frames[1] > 500 && steamvr.shown_straight == frames[1] && to_bridge == frames[0] && writes_before == writes_after && held_up == 0);
    std::printf("way past the bridge: %llu frames through it, %llu straight; %d calls SteamVR would refuse, %d on the wrong swapchain; longest change %.1f ms, %llu frames held up\n", frames[0], frames[1], steamvr.wrong, wrong.load(), longest_change, held_up);
}

// The crash protection for OFXR-Bridge, with this program in SteamVR's place. The card is held back by a gate, so every job is still open:
// memory may be cleared at once if none of ITS jobs is, and never before the last of them is through.
// Without the command list hooks (quad views off) nobody knows whose memory a job used, and every clearing waits for all.
static void run_guard(IDXGIAdapter* adapter, bool with_hooks) {
    ComPtr<ID3D12Device> device;
    HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    auto& guard = uevr::delivery_guard::Guard::get();
    const auto self = (uintptr_t)GetModuleHandleW(nullptr);
    guard.test_as_steamvr(self, self + ((const IMAGE_NT_HEADERS*)(self + ((const IMAGE_DOS_HEADER*)self)->e_lfanew))->OptionalHeader.SizeOfImage);
    const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandQueue> queue;
    HR(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
    queue->SetName(L"OFXR real OpenXR delivery only");
    ComPtr<ID3D12Fence> gate;
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
    UINT64 closed{};
    std::array<ComPtr<ID3D12CommandAllocator>, 4> memory;
    std::array<ComPtr<ID3D12GraphicsCommandList>, 4> lists;
    for (size_t i = 0; i < 4; ++i) {
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&memory[i])));
        HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, memory[i].Get(), nullptr, IID_PPV_ARGS(&lists[i])));
        HR(lists[i]->Close());
    }
    const auto hand_over = [&](size_t i) { ID3D12CommandList* l[]{lists[i].Get()}; guard.before_execute(queue.Get()); queue->ExecuteCommandLists(1, l); guard.after_execute(queue.Get(), 1, l); };
    const auto write = [&](size_t i) { const bool ok = SUCCEEDED(memory[i]->Reset()) && SUCCEEDED(lists[i]->Reset(memory[i].Get(), nullptr)) && SUCCEEDED(lists[i]->Close()); return ok; };
    const auto shut = [&] { queue->Wait(gate.Get(), ++closed); };
    const auto open = [&] { gate->Signal(closed); };
    const auto idle = [&] { ComPtr<ID3D12Fence> f; device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)); queue->Signal(f.Get(), 1); f->SetEventOnCompletion(1, nullptr); };
    // How long clearing takes while the gate opens after 40 ms by itself.
    const auto clear_ms = [&](size_t i) {
        std::thread opener{[&] { Sleep(40); open(); }};
        const auto begun = std::chrono::steady_clock::now();
        EXPECT(write(i));
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun).count();
        opener.join(); return ms;
    };
    hand_over(0); idle(); // The first job turns the guard on.
    // Taken out and put in again, as UEVR does when it hooks the game anew.
    if (with_hooks) { EXPECT(CommandListHooks::get().install(device.Get())); CommandListHooks::get().uninstall(); EXPECT(CommandListHooks::get().install(device.Get())); }
    for (size_t i = 0; i < 4; ++i) { EXPECT(write(i)); hand_over(i); idle(); }
    // Another memory's job is open: no wait.
    EXPECT(write(0)); shut(); hand_over(0);
    const double other = clear_ms(1); EXPECT(with_hooks ? other < 20 : other > 30); idle();
    // Its own is open: until it is through.
    hand_over(1); EXPECT(write(0)); shut(); hand_over(0);
    const double own = clear_ms(0); EXPECT(own > 30); hand_over(0); idle();
    // Two written before either is handed over, a third cleared in between: what the first try lost.
    EXPECT(write(1)); EXPECT(write(2)); shut(); hand_over(1); EXPECT(write(3)); hand_over(2);
    const double second = clear_ms(2); EXPECT(second > 30); hand_over(2); hand_over(3); idle();
    // Written on one thread, handed over by another.
    EXPECT(write(1)); shut(); std::thread{[&] { hand_over(1); }}.join();
    const double threads = clear_ms(1); EXPECT(threads > 30); hand_over(1); idle();
    // The same list twice: the second time nobody said whose memory it is, so all wait.
    EXPECT(write(1)); hand_over(1); shut(); hand_over(1);
    const double twice = clear_ms(1); EXPECT(twice > 30); idle();
    std::printf("crash protection%s: %.1f ms with another memory's job open; %.1f its own, %.1f second of two, %.1f two threads, %.1f handed over twice\n", with_hooks ? "" : ", quad views off", other, own, second, threads, twice);
    // A ring of four as it is used, the card a little behind: hardly any wait is left.
    const auto before = guard.waits();
    for (int n = 0; n < 400; ++n) { EXPECT(write(n % 4)); hand_over(n % 4); }
    idle();
    std::printf("crash protection, ring of four, 400 jobs without a pause: waited %u times\n", guard.waits() - before);
    // Frames past the bridge: SteamVR's job must not run before our writing is done, nor our next writing before its job.
    ComPtr<ID3D12CommandQueue> ours; ComPtr<ID3D12Fence> writing, done;
    HR(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&ours))); HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&writing))); HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
    EXPECT(guard.known());
    ours->Wait(writing.Get(), 1); guard.steamvrs_after_ours(ours.Get()); EXPECT(write(0)); hand_over(0); queue->Signal(done.Get(), 1);
    guard.ours_after_steamvrs(ours.Get()); ours->Signal(done.Get(), 2);
    Sleep(30); const bool too_early = done->GetCompletedValue() != 0; writing->Signal(1);
    HR(done->SetEventOnCompletion(2, nullptr)); EXPECT(!too_early);
    std::printf("crash protection, our pictures and SteamVR's jobs: %s\n", too_early ? "OUT OF ORDER" : "in order");
    if (with_hooks) { CommandListHooks::get().uninstall(); }
}

static void run_paired(IDXGIAdapter* adapter, const char* name) {
    static const char source[] = R"(
cbuffer View : register(CAMERA) { row_major float4x4 m; };
#define pm m
cbuffer Object : register(b1) { float4 place; };
cbuffer Id : register(b2) { uint id; };
float4 VS(uint v : SV_VertexID) : SV_Position {
    uint t = v / 3; float a = t * 0.7 + place.w * 9, b = (v % 3) * 2.1;
    return mul(float4(place.xyz + float3(cos(a + b), sin(a + b), cos(t * 1.3 + b)) * 0.45 + frac(id * 0.137), 1), m);
}
struct Targets { float4 a : SV_Target0, b : SV_Target1, c : SV_Target2, d : SV_Target3, e : SV_Target4; };
Targets PS(float4 p : SV_Position) {
    Targets t; float4 v = float4(frac(p.xy * 0.0137), frac(p.z * 37), frac(id * 0.071));
    t.a = v; t.b = frac(v + pm[2]); t.c = frac(pm[0] * 3 + v.w); t.d = frac(pm[2] * 5 + v.z); t.e = v.wzyx; return t;
}
float4 Sky(float4 p : SV_Position) : SV_Target { return frac(pm[2] * 7 + p.xyxy * 0.003); }
RWByteAddressBuffer count : register(u0);
[numthreads(1, 1, 1)] void CS() { count.InterlockedAdd(0, 1); })";
    constexpr UINT W = 640, H = 352, INNER_W = 480, INNER_H = 300, OBJECTS = 300, VERTICES = 60;
    ComPtr<ID3D12Device> device; HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    ComPtr<ID3DBlob> cs, blob; ComPtr<IDxcBlob> vs, ps, sky;
    auto& hooks = CommandListHooks::get();
    const auto create = hooks.twins().compiler(); EXPECT(create != nullptr); if (create == nullptr) { return; }
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6}; device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
    if (model.HighestShaderModel < D3D_SHADER_MODEL_6_6) { std::printf("paired passes, %s: skipped, no shader model 6.6\n", name); return; }
    ComPtr<IDxcCompiler3> compiler; HR(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)));
    const auto compile = [&](const wchar_t* entry, const wchar_t* target, const wchar_t* camera, ComPtr<IDxcBlob>& out) {
        const DxcBuffer in{source, sizeof(source) - 1, DXC_CP_UTF8}; const wchar_t* args[]{L"-E", entry, L"-T", target, L"-D", camera}; ComPtr<IDxcResult> r; HRESULT hr{E_FAIL};
        if (SUCCEEDED(compiler->Compile(&in, args, 6, nullptr, IID_PPV_ARGS(&r)))) { r->GetStatus(&hr); if (SUCCEEDED(hr)) { r->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&out), nullptr); } } return hr;
    };
    HR(compile(L"VS", L"vs_6_6", L"CAMERA=b0", vs)); HR(compile(L"PS", L"ps_6_6", L"CAMERA=b5", ps)); HR(compile(L"Sky", L"ps_6_6", L"CAMERA=b5", sky));
    std::map<ID3D12PipelineState*, PipelineRecipe> recipes;
    const D3D_SHADER_MACRO camera_slot[]{{"CAMERA", "b0"}, {}};
    HR(D3DCompile(source, sizeof(source) - 1, nullptr, camera_slot, nullptr, "CS", "cs_5_1", 0, 0, &cs, nullptr));
    D3D12_ROOT_PARAMETER rp[4]{};
    rp[0].ParameterType = rp[1].ParameterType = rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].Descriptor.ShaderRegister = 1; rp[3].Descriptor.ShaderRegister = 5;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[2].Constants = {2, 0, 1};
    const D3D12_ROOT_SIGNATURE_DESC rs{4, rp};
    ComPtr<ID3D12RootSignature> root, other_root;
    HR(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)); HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    rp[3].Descriptor.ShaderRegister = 6;
    HR(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)); HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&other_root)));
    const auto pipeline = [&](ID3D12RootSignature* r, UINT colour) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{}; d.pRootSignature = r; d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}; if (colour) { auto* p = colour == 1 ? sky.Get() : ps.Get(); d.PS = {p->GetBufferPointer(), p->GetBufferSize()}; }
        for (auto& b : d.BlendState.RenderTarget) { b.RenderTargetWriteMask = 15; } d.SampleMask = ~0u; d.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE}; d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = colour ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL; d.DepthStencilState.DepthFunc = colour == 5 ? D3D12_COMPARISON_FUNC_EQUAL : colour == 1 ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; d.NumRenderTargets = colour; for (UINT i = 0; i < colour; ++i) { d.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM; } d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> p; device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
        PipelineRecipe r2{}; r2.vs.assign((const char*)d.VS.pShaderBytecode, d.VS.BytecodeLength); r2.ps.assign((const char*)d.PS.pShaderBytecode, d.PS.BytecodeLength); r2.blend = d.BlendState; r2.sample_mask = d.SampleMask; r2.raster = d.RasterizerState;
        std::memcpy(&r2.depth, &d.DepthStencilState, sizeof(d.DepthStencilState)); r2.topology = d.PrimitiveTopologyType; r2.targets.NumRenderTargets = d.NumRenderTargets; std::memcpy(r2.targets.RTFormats, d.RTVFormats, sizeof(d.RTVFormats)); r2.dsv = d.DSVFormat; recipes[p.Get()] = r2;
        return p;
    };
    const auto depth_pso = pipeline(root.Get(), 0), other_pso = pipeline(other_root.Get(), 0), main_pso = pipeline(root.Get(), 5), sky_pso = pipeline(root.Get(), 1);
    EXPECT(depth_pso && other_pso && main_pso && sky_pso); if (!depth_pso || !other_pso || !main_pso || !sky_pso) { return; }
    D3D12_ROOT_PARAMETER cp{D3D12_ROOT_PARAMETER_TYPE_UAV}; const D3D12_ROOT_SIGNATURE_DESC cr{1, &cp}; ComPtr<ID3D12RootSignature> compute_root; ComPtr<ID3D12PipelineState> compute_pso;
    HR(D3D12SerializeRootSignature(&cr, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)); HR(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&compute_root)));
    const D3D12_COMPUTE_PIPELINE_STATE_DESC cd{compute_root.Get(), {cs->GetBufferPointer(), cs->GetBufferSize()}}; HR(device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&compute_pso)));
    const D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}; const D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument};
    ComPtr<ID3D12CommandSignature> signature; HR(device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&signature)));
    const D3D12_INDIRECT_ARGUMENT_DESC work{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH}; const D3D12_COMMAND_SIGNATURE_DESC wd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &work};
    ComPtr<ID3D12CommandSignature> dispatch; HR(device->CreateCommandSignature(&wd, nullptr, IID_PPV_ARGS(&dispatch)));

    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, down{D3D12_HEAP_TYPE_READBACK};
    const auto buffer = [&](const D3D12_HEAP_PROPERTIES& heap, UINT64 size, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        ComPtr<ID3D12Resource> r; device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)); return r;
    };
    // Blocks of 256 bytes: cameras 0-3, indirect draw arguments at 6, indirect compute arguments at 7, then the objects.
    const auto data = buffer(up, (8 + OBJECTS) * 256, D3D12_RESOURCE_STATE_GENERIC_READ); uint8_t* bytes{}; HR(data->Map(0, nullptr, reinterpret_cast<void**>(&bytes)));
    const auto at = [&](UINT block) { return data->GetGPUVirtualAddress() + block * 256ull; };
    Matrix whole{}; whole[0][0] = 1.1; whole[1][1] = 1.4; whole[2][0] = 0.12; whole[2][1] = -0.07; whole[2][3] = 1; whole[3][2] = 0.1;
    const Rect windows[2]{{317, 190, INNER_W, INNER_H}, {55, 301, INNER_W, INNER_H}};
    const auto camera = [&](UINT block, const Matrix& m, float shift) { float f[4][4]; for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { f[r][c] = float(m[r][c]) + (r == 3 ? shift * float(m[0][c]) : 0); } std::memcpy(bytes + block * 256, f, sizeof(f)); };
    for (UINT eye = 0; eye < 2; ++eye) { const float shift = eye ? -0.06f : 0; camera(eye * 2, whole, shift); camera(eye * 2 + 1, window_projection(whole, windows[eye], W * 2, H * 2), shift); }
    const D3D12_DRAW_ARGUMENTS arguments{VERTICES, 1, 0, 0}; std::memcpy(bytes + 6 * 256, &arguments, sizeof(arguments)); const D3D12_DISPATCH_ARGUMENTS once{1, 1, 1}; std::memcpy(bytes + 7 * 256, &once, sizeof(once));
    std::mt19937 random{3}; const auto unit = [&] { return float(random() % 10000) / 5000 - 1; };
    for (UINT o = 0; o < OBJECTS; ++o) { const float z = 3 + (unit() + 1) * 6, p[4]{unit() * z, unit() * z * 0.8f, z, unit()}; std::memcpy(bytes + (8 + o) * 256, p, sizeof(p)); }

    ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12Fence> fence; const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    HR(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))); HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))); UINT64 fence_value{};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W * 2, H * 2, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE clear{DXGI_FORMAT_D32_FLOAT}; constexpr UINT TARGETS = 5; ComPtr<ID3D12Resource> depth, colour[TARGETS]; HR(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&depth)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT place[2]{}; UINT64 size[2]{}; device->GetCopyableFootprints(&td, 0, 1, 0, &place[0], nullptr, nullptr, &size[0]);
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; for (auto& x : colour) { HR(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&x))); }
    device->GetCopyableFootprints(&td, 0, 1, 0, &place[1], nullptr, nullptr, &size[1]);
    ComPtr<ID3D12Resource> read[1 + TARGETS]; for (int i = 0; i < 1 + int(TARGETS); ++i) { read[i] = buffer(down, size[i ? 1 : 0], D3D12_RESOURCE_STATE_COPY_DEST); }
    const auto runs = buffer(gpu, 256, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), runs_read = buffer(down, 256, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12DescriptorHeap> dsvs, rtvs; const D3D12_DESCRIPTOR_HEAP_DESC dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1}, rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, TARGETS};
    HR(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsvs))); HR(device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvs)));
    const auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart(), rtv = rtvs->GetCPUDescriptorHandleForHeapStart(); device->CreateDepthStencilView(depth.Get(), nullptr, dsv); D3D12_CPU_DESCRIPTOR_HANDLE rtvs_at[TARGETS]; for (UINT i = 0; i < TARGETS; ++i) { rtvs_at[i] = {rtv.ptr + i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)}; device->CreateRenderTargetView(colour[i].Get(), nullptr, rtvs_at[i]); }

    EXPECT(hooks.install(device.Get()) && hooks.complete());
    hooks.set_draw_signatures({signature.Get(), nullptr, nullptr});
    ComPtr<ID3D12CommandAllocator> allocators[4]; ComPtr<ID3D12GraphicsCommandList> lists[4];
    for (int i = 0; i < 4; ++i) {
        HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
        HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr, IID_PPV_ARGS(&lists[i]))); HR(lists[i]->Close());
    }
    const D3D12_RECT rects[4]{{0, 0, W, H}, {0, H, INNER_W, H + INNER_H}, {W, 0, W * 2, H}, {W, H, W + INNER_W, H + INNER_H}};
    const auto set_view = [&](ID3D12GraphicsCommandList* l, UINT view, bool cut) {
        const auto& r = rects[view]; const D3D12_VIEWPORT v{float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top), 0, 1}; l->RSSetViewports(1, &v);
        // The inner view's cut is the outer one's, scaled and widened to whole pixels.
        const D3D12_RECT s = !cut ? r : view % 2 ? D3D12_RECT{r.left + 37, r.top + 17, r.left + 413, r.top + 272} : D3D12_RECT{r.left + 50, r.top + 20, r.right - 90, r.bottom - 33}; l->RSSetScissorRects(1, &s);
    };
    // What the engine records for one view: state only when it changes, now and then another pipeline, scissor or root signature.
    // Draws marked as outside the inner views: with groups of four they reach the outer views only, else the mark changes nothing.
    bool marks{}, leave_out{};
    const auto marked_draw = [&](UINT o) { return marks && o % 7 == 1; };
    const auto one_draw = [&](ID3D12GraphicsCommandList* l, UINT o, bool from_buffer) {
        if (from_buffer) { l->ExecuteIndirect(signature.Get(), 1, data.Get(), 6 * 256 + (marked_draw(o) ? 1 : 0), nullptr, 0); } else { l->DrawInstanced(VERTICES, 1 + (marked_draw(o) ? draw_mark::COUNT : 0), 0, 0); }
    };
    const auto depth_draws = [&](ID3D12GraphicsCommandList* l, UINT view, D3D12_GPU_VIRTUAL_ADDRESS eye, UINT first, UINT last, bool half_known) {
        ID3D12RootSignature* bound{};
        if (!half_known) { l->OMSetRenderTargets(0, nullptr, FALSE, &dsv); set_view(l, view, false); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); }
        for (UINT o = first; o < last; ++o) {
            const bool other = o / 25 % 3 == 2; auto* const wanted = other ? other_root.Get() : root.Get();
            if (bound != wanted) { l->SetGraphicsRootSignature(bound = wanted); l->SetPipelineState(other ? other_pso.Get() : depth_pso.Get()); l->SetGraphicsRootConstantBufferView(0, eye); l->SetGraphicsRootConstantBufferView(3, eye); }
            if (o % 40 == 13) { set_view(l, view, true); } else if (o % 40 == 22) { set_view(l, view, false); }
            if (o % 31 == 7) { l->SetGraphicsRootConstantBufferView(3, at(8)); } // One of the two camera slots gets something else.
            l->SetGraphicsRootConstantBufferView(1, at(8 + o)); l->SetGraphicsRoot32BitConstant(2, o, 0);
            if (!(leave_out && view % 2 == 1 && marked_draw(o))) { one_draw(l, o, o % 5 == 3); }
        }
        set_view(l, view, false);
    };
    // Main or sky pass of one view.
    const auto colour_draws = [&](ID3D12GraphicsCommandList* l, UINT view, D3D12_GPU_VIRTUAL_ADDRESS eye, bool is_sky) {
        l->SetGraphicsRootSignature(root.Get()); l->SetPipelineState(is_sky ? sky_pso.Get() : main_pso.Get()); l->OMSetRenderTargets(is_sky ? 1 : TARGETS, rtvs_at, FALSE, &dsv);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->SetGraphicsRootConstantBufferView(0, eye); l->SetGraphicsRootConstantBufferView(3, eye); set_view(l, view, false);
        for (UINT o = 0; o < (is_sky ? 40 : OBJECTS); ++o) {
            if (!is_sky && o % 50 == 20) { set_view(l, view, true); } else if (!is_sky && o % 50 == 29) { set_view(l, view, false); }
            l->SetGraphicsRootConstantBufferView(1, at(8 + o)); l->SetGraphicsRoot32BitConstant(2, is_sky ? o + 3 : o, 0);
            if (!(leave_out && !is_sky && view % 2 == 1 && marked_draw(o))) { one_draw(l, o, o % 5 == 2); }
        }
    };
    using Images = std::vector<uint32_t>[1 + TARGETS];
    // As many as a round lens takes: 160, in steps, at two corners.
    std::vector<D3D12_RECT> corners{}, *hidden{};
    for (LONG i = 0; i < 80; ++i) { corners.push_back({0, i * 2, 170 - i * 2, i * 2 + 2}); corners.push_back({LONG(W) * 2 - 10 - i, LONG(H) - 170 + i * 2, LONG(W) * 2, LONG(H) - 168 + i * 2}); }
    uint64_t shared{}, missed{}; uint32_t runs_seen{};
    const auto picture = [&](int size, Images& out) { // Views per group: 0, 2 or 4.
        const bool paired = size != 0, all = size == 4;
        for (int i = 0; i < 4; ++i) { allocators[i]->Reset(); lists[i]->Reset(allocators[i].Get(), nullptr); }
        auto *const l = lists[0].Get(), *const last = lists[1].Get(); const float black[4]{};
        l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr); for (const auto& x : rtvs_at) { l->ClearRenderTargetView(x, black, 0, nullptr); }
        hooks.paired().take_paired(); hooks.paired().take_missed();
        const auto marked = [&](UINT eye, UINT min, UINT max) { return hooks.paired().mark({0, UINT(size), {rects[eye * 2], rects[eye * 2 + 1], rects[2], rects[3]}, min, max, max == 0 ? hidden : nullptr}, {bytes + eye * 512, bytes + eye * 512 + 256, bytes + 512, bytes + 768}, 64); };
        D3D12_GPU_VIRTUAL_ADDRESS eyes[2]{at(0), at(2)};
        if (paired) {
            const D3D12_GPU_VIRTUAL_ADDRESS d[2]{marked(0, 0, 0), all ? 0 : marked(1, 0, 0)};
            // The left eye is begun on this thread and finished on another; the right eye is recorded at the same time.
            depth_draws(l, 0, d[0], 0, 120, false);
            std::thread left{[&] { depth_draws(l, 0, d[0], 120, OBJECTS, true); }}, right{[&] { if (all) { return; } depth_draws(last, 2, d[1], 0, OBJECTS, false); }};
            left.join(); right.join();
            eyes[0] = marked(0, 5, 8); if (!all) { eyes[1] = marked(1, 5, 8); }
        } else { depth_draws(l, 0, at(0), 0, OBJECTS, false); for (const UINT v : {2u, 1u, 3u}) { depth_draws(last, v, at(v), 0, OBJECTS, false); } }
        for (UINT eye = 0; eye < 2; ++eye) {
            if (!all || eye == 0) { colour_draws(last, eye * 2, eyes[eye], false); }
            // Compute work right behind the main pass, whose targets, viewport and camera are all still set: exactly once.
            last->SetComputeRootSignature(compute_root.Get()); last->SetPipelineState(compute_pso.Get()); last->SetComputeRootUnorderedAccessView(0, runs->GetGPUVirtualAddress());
            last->ExecuteIndirect(dispatch.Get(), 1, data.Get(), 7 * 256, nullptr, 0);
            if (!paired) { colour_draws(last, eye * 2 + 1, at(eye * 2 + 1), false); }
            // The sky uses the marked camera too, but every view draws its own.
            colour_draws(last, eye * 2, eyes[eye], true); colour_draws(last, eye * 2 + 1, at(eye * 2 + 1), true);
        }
        shared = hooks.paired().take_paired(); missed = hooks.paired().take_missed();
        for (UINT i = 0; i < 1 + TARGETS; ++i) {
            D3D12_RESOURCE_BARRIER b{}; b.Transition = {i ? colour[i - 1].Get() : depth.Get(), 0, i ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE}; last->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION from{b.Transition.pResource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{read[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; to.PlacedFootprint = place[i ? 1 : 0];
            last->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr); std::swap(b.Transition.StateBefore, b.Transition.StateAfter); last->ResourceBarrier(1, &b);
        }
        D3D12_RESOURCE_BARRIER b{}; b.Transition = {runs.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE}; last->ResourceBarrier(1, &b);
        last->CopyBufferRegion(runs_read.Get(), 0, runs.Get(), 0, 4);
        for (auto& c : lists) { HR(c->Close()); }
        ID3D12CommandList* const run[]{lists[0].Get(), lists[1].Get()}; queue->ExecuteCommandLists(2, run); HR(queue->Signal(fence.Get(), ++fence_value)); HR(fence->SetEventOnCompletion(fence_value, nullptr)); HR(device->GetDeviceRemovedReason());
        uint32_t* total{}; HR(runs_read->Map(0, nullptr, reinterpret_cast<void**>(&total))); runs_seen = *total; runs_read->Unmap(0, nullptr);
        for (UINT i = 0; i < 1 + TARGETS; ++i) {
            const auto& from = place[i ? 1 : 0]; uint8_t* p{}; HR(read[i]->Map(0, nullptr, reinterpret_cast<void**>(&p))); out[i].resize(size_t(W) * 2 * H * 2);
            for (UINT y = 0; y < H * 2; ++y) { std::memcpy(&out[i][size_t(y) * W * 2], p + from.Offset + size_t(y) * from.Footprint.RowPitch, W * 8); }
            read[i]->Unmap(0, nullptr);
        }
    };
    Images want, got;
    const auto wrong = [&](size_t i) { size_t n = want[i].size() != got[i].size(); for (size_t k = 0; k < want[i].size() && k < got[i].size(); ++k) { n += want[i][k] != got[i][k]; } return n; };
    picture(0, want); EXPECT(runs_seen == 2 && shared == 0);
    picture(4, got); size_t four_wrong{}; for (UINT i = 0; i <= TARGETS; ++i) { four_wrong += wrong(i); }
    EXPECT(four_wrong == 0 && shared == OBJECTS * 2 && missed == 0 && runs_seen == 4);
    picture(2, got); const auto runs_total = runs_seen; const auto together = shared;
    // Again with one call for both views, once the two-view pipelines are there. One pipeline is left without: it must go on as before.
    const auto recipe = [&](ID3D12PipelineState* p) { return p == other_pso.Get() ? std::optional<PipelineRecipe>{} : std::optional{recipes.at(p)}; };
    const bool twins = hooks.twins().start(device.Get(), recipe);
    Images once_each; size_t instanced_wrong{}; uint64_t instanced{};
    if (twins) {
        picture(4, once_each); picture(2, once_each); for (int i = 0; i < 400 && hooks.twins().counts().waiting != 0; ++i) { Sleep(10); }
        const auto counts = hooks.twins().counts(); EXPECT(counts.made == 2 && counts.refused == 1);
        hooks.paired().take_instanced(); picture(2, once_each); instanced = hooks.paired().take_instanced();
        for (UINT i = 0; i <= TARGETS; ++i) { for (size_t k = 0; k < want[i].size(); ++k) { instanced_wrong += want[i][k] != once_each[i][k]; } }
        EXPECT(instanced_wrong == 0 && instanced == OBJECTS * 2 + 200 * 2 && shared == OBJECTS * 4 && missed == 0);
        picture(4, once_each); const auto four_instanced = hooks.paired().take_instanced(); four_wrong = 0;
        for (UINT i = 0; i <= TARGETS; ++i) { for (size_t k = 0; k < want[i].size(); ++k) { four_wrong += want[i][k] != once_each[i][k]; } }
        EXPECT(four_wrong == 0 && four_instanced == OBJECTS + 200 && shared == OBJECTS * 2 && missed == 0);
        std::printf("four views from one draw, %s: %llu of %llu draws, %zu texels wrong\n", name, (unsigned long long)four_instanced, (unsigned long long)shared, four_wrong);
    }
    std::printf("one call for two views, %s: %s, %llu of %llu draws, %zu texels wrong\n", name, twins ? "on" : hooks.twins().why(), (unsigned long long)instanced, (unsigned long long)shared, instanced_wrong);
    // Marked draws, with one-view and two-view pipelines mixed, and in groups of two, where they must still reach every view.
    {
        Images fewer, seen; marks = leave_out = true; picture(0, fewer); leave_out = false; hooks.paired().take_skipped();
        picture(4, seen); const auto skipped = hooks.paired().take_skipped(); size_t bad{}, changed{}, bad_two{}, bad_eye{};
        for (UINT i = 0; i <= TARGETS; ++i) { for (size_t k = 0; k < want[i].size(); ++k) { bad += seen[i][k] != fewer[i][k]; changed += want[i][k] != fewer[i][k]; } }
        picture(2, seen); for (UINT i = 0; i <= TARGETS; ++i) { for (size_t k = 0; k < want[i].size(); ++k) { bad_two += seen[i][k] != want[i][k]; } }
        hooks.paired().pair_by_size.store(false); picture(4, seen); hooks.paired().pair_by_size.store(true); marks = false;
        for (UINT i = 0; i <= TARGETS; ++i) { for (size_t k = 0; k < want[i].size(); ++k) { bad_eye += seen[i][k] != want[i][k]; } }
        EXPECT(bad == 0 && bad_two == 0 && bad_eye == 0 && changed > 1000 && skipped == uint64_t((OBJECTS + 5) / 7) * 2);
        std::printf("draws left out of the inner views, %s: %llu, %zu texels wrong of %zu changed; groups of two %zu wrong, by eye %zu wrong\n", name, (unsigned long long)skipped, bad, changed, bad_two, bad_eye);
    }
    // With the hidden area filled: nearest depth and no colour inside it, to the bit the same everywhere else. In one list and in two.
    for (const int size : {4, 2}) {
        hidden = &corners; hooks.paired().take_masked(); Images masked; picture(size, masked); hidden = nullptr; const auto fills = hooks.paired().take_masked();
        size_t inside{}, outside{}, count{}; const float nearest = 1; uint32_t one{}; std::memcpy(&one, &nearest, 4);
        for (size_t k = 0; k < want[0].size(); ++k) {
            const LONG x = LONG(k % (W * 2)), y = LONG(k / (W * 2)); bool in{}; for (const auto& r : corners) { in |= x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
            count += in;
            if (in) { inside += masked[0][k] != one || masked[3][k] != 0; } else { for (UINT i = 0; i <= TARGETS; ++i) { outside += masked[i][k] != want[i][k]; } }
        }
        EXPECT(inside == 0 && outside == 0 && count > 10000 && fills == (size == 4 ? 1u : 2u));
        std::printf("hidden area, %s, groups of %d: %zu texels, %zu wrong inside, %zu outside, filled %llu times\n", name, size, count, inside, outside, (unsigned long long)fills);
    }
    size_t lit[2][4]{}, colours{};
    for (int i = 0; i < 2; ++i) for (size_t k = 0; k < want[i * 3].size(); ++k) { lit[i][(k % (W * 2) >= W) * 2 + (k / (W * 2) >= H)] += want[i * 3][k] != 0; } // Depth, and a target only the main pass writes.
    for (const auto& i : lit) for (const auto n : i) { EXPECT(n > W * H / 20); } // Empty pictures would also be equal.
    const auto depth_wrong = wrong(0); for (UINT i = 1; i <= TARGETS; ++i) { colours += wrong(i); }
    // Two compute jobs per picture. The buffer keeps counting from one picture to the next.
    EXPECT(!want[0].empty() && depth_wrong == 0 && colours == 0 && together == OBJECTS * 4 && missed == 0 && runs_total == 6);
    // Without the draw signatures the indirect draws cannot be shared, so this same comparison must fail: it does see a missing draw.
    hooks.set_draw_signatures({}); picture(2, got); const auto control = wrong(0), control_main = wrong(3);
    EXPECT(control > 100 && control_main > 100 && shared < OBJECTS * 4);
    hooks.uninstall(); hooks.twins().clear();
    std::printf("paired passes, %s: %zu depth and %zu colour texels wrong, %llu draws shared, %llu missed, compute ran %u times for 6; covered %zu %zu %zu %zu; control: %zu and %zu wrong\n", name, depth_wrong, colours,
        (unsigned long long)together, (unsigned long long)missed, runs_total, lit[1][0], lit[1][1], lit[1][2], lit[1][3], control, control_main);
}

// The busy watch: a thread that works in a known chain with a known object must be seen in that chain, with that object.
namespace busy_test {
std::atomic<bool> stop{};
std::atomic<uint64_t> work{};
struct Thing { uint64_t value[8]{}; };
__declspec(noinline) double inner(Thing* thing, int n) {
    double sum{};
    for (int i = 0; i < n; ++i) { thing->value[i % 8] += i; sum += std::sqrt(double(thing->value[(i + 3) % 8])); }
    return sum + double(thing->value[0]);
}
__declspec(noinline) double middle(Thing* thing, int n) {
    alignas(16) volatile double room[600]{};
    for (int i = 0; i < 4; ++i) { room[i * 7] = room[i * 7] + inner(thing, n + i); }
    return room[0] + room[7];
}
__declspec(noinline) void outer(Thing* thing) { while (!stop) { work += uint64_t(middle(thing, 20000)) & 1; thing->value[1] = 1; } }

void run() {
    using uevr::quad_views::BusyWatch;
    auto* const thing = new Thing{};
    std::atomic<HANDLE> handle{};
    std::thread busy{[&] { handle = BusyWatch::open_self(); outer(thing); }};
    while (handle.load() == nullptr) { Sleep(1); }
    const auto seen = BusyWatch::observe(handle.load(), 200, 2);
    stop = true;
    busy.join();
    const auto start_of = [](auto* f) {
        auto at = reinterpret_cast<uintptr_t>(f);
        if (*reinterpret_cast<uint8_t*>(at) == 0xE9) { at += 5 + *reinterpret_cast<int32_t*>(at + 1); }
        return at;
    };
    size_t whole{};
    for (const auto& way : seen.ways) {
        const auto o = std::ranges::find(way, start_of(&outer)), m = std::ranges::find(way, start_of(&middle));
        if (o != way.end() && m == o + 1) { ++whole; }
    }
    const auto held = seen.held.contains(reinterpret_cast<uintptr_t>(thing)) ? seen.held.at(reinterpret_cast<uintptr_t>(thing)) : 0;
    std::printf("busy watch: %zu looks, chain whole in %zu, object seen in %zu; %s\n", seen.looks, whole, held, BusyWatch::main_way(seen).c_str());
    if (seen.looks < 190 || whole * 100 < seen.looks * 95 || held * 100 < seen.looks * 95) { ++failures; std::printf("FAIL busy watch\n"); }
}
} // namespace busy_test

int main(int argc, char** argv) {
    ComPtr<ID3D12Debug> debug;
    { // Before the debug layer, which wraps the command lists.
        ComPtr<IDXGIFactory6> plain; ComPtr<IDXGIAdapter1> first;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&plain))) && SUCCEEDED(plain->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&first)))) { run_counters(first.Get()); run_paired(first.Get(), "graphics card"); }
        first.Reset();
        if (plain && SUCCEEDED(plain->EnumWarpAdapter(IID_PPV_ARGS(&first)))) { run_paired(first.Get(), "software"); }
    }
    if (argc > 1 && std::strcmp(argv[1], "busy") == 0) { busy_test::run(); std::printf("busy watch: %d failed\n", failures); return failures ? 1 : 0; }
    if (argc > 1 && std::strcmp(argv[1], "way") == 0) { run_way(); std::printf("way past the bridge: %d failed\n", failures); return failures ? 1 : 0; }
    if (argc > 1 && std::strcmp(argv[1], "guard") == 0) { // Its own process: it hooks Direct3D for good. "guard top": with the command list hooks.
        ComPtr<IDXGIFactory6> plain; ComPtr<IDXGIAdapter1> first;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&plain))) && SUCCEEDED(plain->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&first)))) { run_guard(first.Get(), argc > 2); } else { ++failures; }
        std::printf("crash protection: %d failed\n", failures);
        return failures ? 1 : 0;
    }
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) { debug->EnableDebugLayer(); }
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) { return 1; }
    ComPtr<IDXGIAdapter1> adapter;
    // "warp", "ours" (the warp of Alternate Frame Warping) or "composite" does only that part, so that they can run side by side. "ours 2": only its third scene.
    const auto scene = [&](int n) { return argc < 3 || std::atoi(argv[2]) == n; };
    const bool all = argc < 2, ours = all || std::strcmp(argv[1], "ours") == 0, warps = all || std::strcmp(argv[1], "warp") == 0, composites = all || std::strcmp(argv[1], "composite") == 0;
    if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))) { if (composites) { run(adapter.Get(), "software", false); } if (warps) { warp(adapter.Get(), "warp, software", false); } if (argc > 2 && ours && scene(0)) { /* Takes many minutes: only when asked for. */ warp(adapter.Get(), "UEVR's warp, software", false, false, false, true); } }
    adapter.Reset();
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
        if (composites) { run(adapter.Get(), "graphics card", false); run(adapter.Get(), "graphics card, full size", true); }
        if (ours) {
            if (scene(1)) { warp(adapter.Get(), "UEVR's warp, graphics card", false, false, false, true); }
            if (scene(2)) { warp(adapter.Get(), "UEVR's warp, full size", true, false, false, true); }
            if (scene(3)) { warp(adapter.Get(), "UEVR's warp, both centres drawn", false, true, false, true); }
            if (scene(4)) { warp(adapter.Get(), "UEVR's warp, the kind changes", false, false, true, true); }
        }
        if (warps) { warp(adapter.Get(), "warp, graphics card", false); warp(adapter.Get(), "warp, full size", true); warp(adapter.Get(), "both centres drawn", false, true); warp(adapter.Get(), "both centres drawn, full size", true, true); warp(adapter.Get(), "kinds changing", false, true, true); }
    }
    std::printf("quad-view compositor: %d failed\n", failures);
    return failures ? 1 : 0;
}
