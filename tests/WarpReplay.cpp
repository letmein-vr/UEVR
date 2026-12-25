// Does the frame warp of a recording (WarpRecorder.hpp) again, without the game: warp-replay <recording> <frame> <out> [tint]
// Writes for that frame: `now.raw`, the made eye as the headset got it; `next.raw`, the same eye made for the place where the
// frame after it was drawn; `tint.raw`, that by where each pixel came from; `true.raw` and `true_depth.raw`, that frame as drawn;
// `old.raw`, `new.raw`: the two sources; `live.raw`, what the game's own run made, where it was recorded. And shape.txt.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "mods/vr/FrameWarp.hpp"

using namespace uevr::quad_views;
using Microsoft::WRL::ComPtr;
#define HR(x) do { const HRESULT hr = (x); if (FAILED(hr)) { std::printf("failed 0x%08lx: %s\n", (unsigned long)hr, #x); std::exit(2); } } while (0)

struct Recorded { RecordedFrame head{}; std::vector<uint8_t> data{}; bool good{}; };
static Recorded load(const std::filesystem::path& folder, int index) {
    char name[32]; std::snprintf(name, sizeof(name), "f%03d.bin", index);
    Recorded r{};
    std::ifstream file{folder / name, std::ios::binary};
    if (!file || !file.read((char*)&r.head, sizeof(r.head)) || r.head.magic != RecordedFrame::MAGIC || r.head.size != sizeof(RecordedFrame) || r.head.parts > r.head.part.size() || r.head.bytes > (1ull << 31) || !r.head.frame.eye) { return r; }
    r.data.resize(size_t(r.head.bytes));
    r.good = bool(file.read((char*)r.data.data(), std::streamsize(r.data.size())));
    return r;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) { std::printf("warp-replay <recording> <frame> <out> [tint]\n"); return 2; }
    const std::filesystem::path folder{argv[1]}, out{argv[3]};
    const int wanted = _wtoi(argv[2]), tint = argc > 4 ? _wtoi(argv[4]) : 0;
    std::filesystem::create_directories(out);
    auto last = load(folder, wanted), next = load(folder, wanted + 1), first = load(folder, wanted - 1);
    if (!last.good || !first.good || first.head.burst != last.head.burst || *first.head.frame.eye == *last.head.frame.eye) { std::printf("no two frames in a row\n"); return 1; }
    const bool truth = next.good && next.head.burst == last.head.burst && *next.head.frame.eye == *first.head.frame.eye;

    ComPtr<ID3D12Device> device; ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence;
    HR(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    HR(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    UINT64 fence_value{};
    const auto run = [&] {
        HR(list->Close());
        ID3D12CommandList* const lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        HR(queue->Signal(fence.Get(), ++fence_value)); HR(fence->SetEventOnCompletion(fence_value, nullptr));
        HR(device->GetDeviceRemovedReason());
        HR(allocator->Reset()); HR(list->Reset(allocator.Get(), nullptr));
    };
    const auto memory = [&](D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state) {
        const D3D12_HEAP_PROPERTIES heap{type};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ComPtr<ID3D12Resource> r; HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&r))); return r;
    };
    const auto& h = last.head;
    const auto format = DXGI_FORMAT(h.part[0].format);
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC grid_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, h.grid_w, h.grid_h, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> grid;
    HR(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &grid_desc, FrameWarp::READ, nullptr, IID_PPV_ARGS(&grid)));
    // The view's format is what a typeless picture is read as; the recorder keeps the texture's own.
    const auto view = format == DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM : format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM : format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : format;
    FrameWarp warp;
    if (!warp.setup(device.Get(), grid.Get(), view)) { std::printf("the warp could not be set up\n"); return 2; }
    auto& tap = DepthTap::get();
    const auto& layout = h.frame.layout;
    const uint32_t column = layout.column(), rows = layout.target_h(), pixel = format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? 8 : 4;
    const uint32_t pitch = (column * pixel + 255) & ~255u;
    const auto readback = memory(D3D12_HEAP_TYPE_READBACK, uint64_t(pitch) * rows, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto save = [&](const char* name) {
        const D3D12_TEXTURE_COPY_LOCATION src{warp.made(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = {0, {format, column, rows, 1, pitch}};
        const D3D12_BOX box{0, 0, 0, column, rows, 1};
        change_state(list.Get(), warp.made(), FrameWarp::READ, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&to, 0, 0, 0, &src, &box);
        change_state(list.Get(), warp.made(), D3D12_RESOURCE_STATE_COPY_SOURCE, FrameWarp::READ);
        run();
        const uint8_t* data{};
        HR(readback->Map(0, nullptr, (void**)&data));
        std::ofstream file{out / name, std::ios::binary};
        for (uint32_t y = 0; y < rows; ++y) { file.write((const char*)data + size_t(pitch) * y, std::streamsize(column) * pixel); }
        readback->Unmap(0, nullptr);
    };
    // Shows a recorded frame to the warp, as the game would have.
    const auto show = [&](const Recorded& r) {
        const auto upload = memory(D3D12_HEAP_TYPE_UPLOAD, r.head.bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* data{};
        HR(upload->Map(0, nullptr, &data)); std::memcpy(data, r.data.data(), r.data.size()); upload->Unmap(0, nullptr);
        const std::array<ID3D12Resource*, 3> to{grid.Get(), tap.fresh(), tap.fresh_move()};
        const std::array<D3D12_RESOURCE_STATES, 3> state{FrameWarp::READ, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        for (int i = 0; i < 3; ++i) { change_state(list.Get(), to[i], state[i], D3D12_RESOURCE_STATE_COPY_DEST); }
        for (uint32_t i = 0; i < r.head.parts; ++i) {
            const auto& p = r.head.part[i];
            if (p.what > 2) { continue; }
            D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            src.PlacedFootprint = {p.offset, {DXGI_FORMAT(p.format), p.w, p.h, 1, p.pitch}};
            const D3D12_TEXTURE_COPY_LOCATION dst{to[p.what], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            list->CopyTextureRegion(&dst, p.x + (p.what == 0 ? (*r.head.frame.eye & 1) * column : 0), p.y, 0, &src, nullptr);
        }
        for (int i = 0; i < 3; ++i) { change_state(list.Get(), to[i], D3D12_RESOURCE_STATE_COPY_DEST, state[i]); }
        tap.pretend(r.head.depth);
        if (!warp.record(list.Get(), r.head.frame)) { std::printf("the warp refused frame %u\n", r.head.frame.frame); std::exit(2); }
        run();
    };
    const auto write_part = [&](const Recorded& r, uint32_t what, const char* name, bool append = false) {
        for (uint32_t i = 0; i < r.head.parts; ++i) {
            const auto& p = r.head.part[i];
            if (p.what != what || p.y >= r.head.grid_h) { continue; }
            std::ofstream file{out / name, append ? std::ios::binary | std::ios::app : std::ios::binary};
            const uint32_t bytes = what == 0 || what == 3 ? pixel : what == 1 ? 4 : 8;
            for (uint32_t y = 0; y < p.h; ++y) { file.write((const char*)r.data.data() + p.offset + size_t(p.pitch) * y, std::streamsize(p.w) * bytes); }
            append = what == 1 || what == 2; // Outer, then inner.
        }
    };
    // Recordings of 2026-12-24 have the player's place before the steady camera: with a head held still, the eye's own place tells it.
    if (std::getenv("WARP_BODY_BY_EYE") != nullptr) {
        for (auto* const r : {&first, &last, &next}) { for (auto& v : r->head.frame.views) { v.body = v.pose.location; } }
    }
    show(first);
    warp.tint = tint;
    show(last);
    save("now.raw");
    write_part(first, 0, "old.raw"); write_part(last, 0, "new.raw"); write_part(last, 3, "live.raw");
    if (truth) {
        // What stands still must then be the same picture, however the head moved.
        auto frame = last.head.frame;
        const uint32_t held = *first.head.frame.eye & 1;
        for (const bool inner : {false, true}) { frame.views[view_of(held, inner)] = next.head.frame.views[view_of(held, inner)]; frame.views[view_of(held ^ 1, inner)].body = next.head.frame.views[view_of(held, inner)].body; }
        // And what moves by itself goes on for one more frame.
        warp.later = float(next.head.frame.frame - frame.frame);
        frame.frame = next.head.frame.frame;
        for (const int kind : {tint, 1}) {
            warp.tint = kind;
            if (!warp.record(list.Get(), frame)) { return 2; }
            run();
            save(kind == 1 ? "tint.raw" : "next.raw");
        }
        write_part(next, 0, "true.raw"); write_part(next, 1, "true_depth.raw"); write_part(next, 2, "true_move.raw"); write_part(last, 1, "new_depth.raw");
        write_part(first, 1, "old_depth.raw"); write_part(first, 2, "old_move.raw"); write_part(last, 2, "new_move.raw");
    }
    std::ofstream shape{out / "shape.txt"};
    shape.precision(15);
    // The cameras, for warpdiag.py: place, forward, right, up, projection x y and shifts, the player's place.
    const auto camera = [&](const char* name, const WarpView& v) {
        shape << name;
        for (const double x : v.pose.location) { shape << ' ' << x; }
        for (const auto& axis : axes_of(v.pose.rotation)) { for (const double x : axis) { shape << ' ' << x; } }
        shape << ' ' << v.lens[0][0] << ' ' << v.lens[1][1] << ' ' << v.lens[2][0] << ' ' << v.lens[2][1];
        for (const double x : v.body) { shape << ' ' << x; }
        shape << '\n';
    };
    if (truth) {
        const uint32_t held = *first.head.frame.eye & 1;
        for (const bool inner : {false, true}) { camera(inner ? "old_inner" : "old_outer", first.head.frame.views[view_of(held, inner)]); camera(inner ? "true_inner" : "true_outer", next.head.frame.views[view_of(held, inner)]); }
    }
    shape << "format " << uint32_t(format) << "\nw " << column << "\nh " << rows << "\nouter " << layout.outer_w << ' ' << layout.outer_h << "\ninner " << layout.view_w << ' ' << layout.view_h
          << "\ndepth " << h.depth[0].w << ' ' << h.depth[0].h << ' ' << h.depth[1].w << ' ' << h.depth[1].h << "\nnear " << h.frame.views[0].lens[3][2] << "\ntruth " << truth << "\nboth " << h.frame.both_centres
          << "\nframes " << first.head.frame.frame << ' ' << h.frame.frame << ' ' << (truth ? next.head.frame.frame : 0) << "\nheld " << (*first.head.frame.eye & 1) << '\n';
    return 0;
}
