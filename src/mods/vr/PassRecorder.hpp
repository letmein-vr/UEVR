#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <d3d12.h>
#include <spdlog/spdlog.h>

#include "d3d12/ComPtr.hpp"

// For finding out what goes wrong inside a frame of the game: saves the pictures its passes make (whatever is rendered or
// written at the render size and read afterwards) in a few frames in a row, in the order they were made.
namespace vrmod {
class PassRecorder {
public:
    struct FileHeader {
        char magic[4]{'P', 'A', 'S', '1'};
        int32_t frame{};
        uint32_t native{}; // 2: without Ghosting Fix
        uint32_t num_images{};
    };

    struct ImageHeader {
        uint32_t width{};
        uint32_t height{};
        uint32_t format{};
        uint32_t row_size{};
        uint32_t state_before{};
        uint32_t state_after{};
        uint32_t flags{};
        uint32_t work{}; // compute work recorded before it
        uint64_t resource{};
        uint64_t offset{};
        uint32_t pitch{};
        uint32_t subresource{}; // 0x80000000: only noted, no picture
        char name[64]{};
    };

    ~PassRecorder() {
        if (m_writer.joinable()) {
            m_writer.join();
        }
    }

    // native: both eyes are in one picture, and nothing else is recorded with it.
    void request(bool native, bool ghosting_fix, const std::filesystem::path& folder) {
        std::scoped_lock _{m_mutex};
        if (m_state != State::IDLE) {
            return;
        }
        m_folder = folder;
        m_native = native;
        m_ghosting_fix = ghosting_fix;
        m_start = std::chrono::steady_clock::now() + std::chrono::seconds{8};
        m_num_buffers = 0;
        m_last_frame = -1;
        m_state = State::PREPARE;
        spdlog::info("[AFW] Pass recorder: started ({}, Ghosting Fix {})", native ? "native stereo" : "AFW", ghosting_fix ? "on" : "off");
    }

    bool active() const { return m_state.load(std::memory_order_relaxed) != State::IDLE; }

    const char* status() const {
        switch (m_state.load()) {
        case State::IDLE: return m_done ? "Done" : "";
        case State::PREPARE:
        case State::ARMED: return "Starting in a few seconds, close the menu";
        default: return "Recording";
        }
    }

    // A texture at any other place in the frame, resource in state.
    void snapshot(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES state, int frame,
        uint32_t work, const char* label)
    {
        std::scoped_lock _{m_mutex};
        if (m_state != State::RECORDING || frame != m_last_frame || resource == nullptr) {
            return;
        }
        copy(device, cmd_list, {resource, 0, state, state}, resource->GetDesc(), 0, true, frame, work, label);
    }

    // go: the frame recorder has begun (AFW).
    void on_barrier(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier, uint32_t width, uint32_t height,
        int frame, bool go, uint32_t work)
    {
        std::scoped_lock _{m_mutex};
        if (frame != m_last_frame) {
            m_last_frame = frame;
            next_frame(device, frame, go);
        }
        if (m_state != State::RECORDING || width == 0) {
            return;
        }
        // Every step of the velocity is noted, on any kind of list.
        if (const auto d = barrier.Transition.pResource->GetDesc(); d.Format == DXGI_FORMAT_R16G16B16A16_UNORM && d.Width == width && d.Height == height) {
            copy(device, cmd_list, barrier.Transition, d, 0, false, frame, work, barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE ? "step" : "split step");
        }
        if (cmd_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            return;
        }

        constexpr auto WRITTEN = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE;
        const auto& t = barrier.Transition;
        if (barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY || (t.StateBefore & WRITTEN) == 0 || (t.StateAfter & WRITTEN) != 0) {
            return;
        }

        const auto desc = t.pResource->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || desc.Width < 64 || desc.Height < 64) {
            return;
        }

        const UINT first = t.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? 0 : t.Subresource;
        const auto near_to = [](uint64_t a, uint64_t b) { return a + 2 >= b && a <= b + 2; };
        const bool full = near_to(desc.Width, width) && near_to(desc.Height, height);
        const bool half = near_to(desc.Width, width / 2) && near_to(desc.Height, height / 2);
        const bool depth_pyramid = desc.MipLevels > 3 && desc.Width >= 512 && desc.DepthOrArraySize == 1 &&
            (desc.Format == DXGI_FORMAT_R16_FLOAT || desc.Format == DXGI_FORMAT_R32_FLOAT);
        bool take = first % desc.MipLevels == 0 && (full || half || depth_pyramid) && wanted(desc.Format);

        // The light masks and the depth are given back dozens of times.
        auto& notes = m_slots[frame - m_first_frame].images;
        if (take && (is_repeated(desc.Format))) {
            take = std::count_if(notes.begin(), notes.end(), [&](const ImageHeader& i) {
                return i.resource == (uint64_t)t.pResource && i.subresource == first;
            }) < 2;
        }

        copy(device, cmd_list, t, desc, first, take, frame, work);
        if (take && t.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && desc.DepthOrArraySize > 1) {
            copy(device, cmd_list, t, desc, desc.MipLevels, take, frame, work); // second slice
        }
    }

private:
    void copy(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_TRANSITION_BARRIER& t, const D3D12_RESOURCE_DESC& desc,
        UINT subresource, bool take, int frame, uint32_t work, const char* label = "")
    {
        const auto what = fmt::format("{} type {} list {:x} thread {}", label, (int)cmd_list->GetType(), ((uintptr_t)cmd_list >> 4) & 0xFFFFFF, GetCurrentThreadId());
        auto& slot = m_slots[frame - m_first_frame];
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT num_rows{};
        UINT64 row_size{};
        UINT64 size{};
        const auto offset = (slot.used + 511) & ~511ull;
        device->GetCopyableFootprints(&desc, subresource, 1, offset, &footprint, &num_rows, &row_size, &size);
        if (take && (size == UINT64_MAX || offset + size > slot.size)) {
            ++slot.left_out;
            take = false;
        }
        if (!take) {
            if (slot.images.size() < 1500) {
                slot.images.push_back({(uint32_t)desc.Width, (uint32_t)desc.Height, (uint32_t)desc.Format, 0, (uint32_t)t.StateBefore,
                    (uint32_t)t.StateAfter, (uint32_t)desc.Flags, work, (uint64_t)t.pResource, 0, 0, subresource | 0x80000000u});
                what.copy(slot.images.back().name, 63);
            }
            return;
        }

        D3D12_RESOURCE_BARRIER ours{};
        ours.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        ours.Transition = {t.pResource, subresource, t.StateAfter, D3D12_RESOURCE_STATE_COPY_SOURCE};
        const bool needs_barrier = (t.StateAfter & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
        if (needs_barrier) {
            cmd_list->ResourceBarrier(1, &ours);
        }
        D3D12_TEXTURE_COPY_LOCATION to{slot.buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION from{t.pResource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = subresource;
        cmd_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        if (needs_barrier) {
            std::swap(ours.Transition.StateBefore, ours.Transition.StateAfter);
            cmd_list->ResourceBarrier(1, &ours);
        }

        ImageHeader header{footprint.Footprint.Width, num_rows, (uint32_t)desc.Format, (uint32_t)row_size, (uint32_t)t.StateBefore, (uint32_t)t.StateAfter,
            (uint32_t)desc.Flags, work, (uint64_t)t.pResource, footprint.Offset, footprint.Footprint.RowPitch, subresource};
        what.copy(header.name, 63);
        slot.images.push_back(header);
        slot.used = offset + size;
    }

    static constexpr uint32_t NUM_FRAMES = 6; // half as many in native, twice as large
    static constexpr UINT64 FRAME_BYTES = 448ull << 20;
    static constexpr int FLUSH_FRAMES = 30;

    enum class State { IDLE, PREPARE, ARMED, RECORDING, FLUSHING, WRITING };

    struct Slot {
        d3d12::ComPtr<ID3D12Resource> buffer{};
        UINT64 size{};
        UINT64 used{};
        uint32_t left_out{};
        std::vector<ImageHeader> images{};
    };

    static bool is_repeated(DXGI_FORMAT format) {
        return format == DXGI_FORMAT_B8G8R8A8_TYPELESS || format == DXGI_FORMAT_R32G8X24_TYPELESS || format == DXGI_FORMAT_R32_TYPELESS;
    }

    static bool wanted(DXGI_FORMAT format) {
        switch (format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:
            return true;
        default:
            return false;
        }
    }

    int frames() const { return m_native ? NUM_FRAMES / 2 : NUM_FRAMES; }

    void next_frame(ID3D12Device* device, int frame, bool go) {
        switch (m_state.load()) {
        case State::PREPARE: { // one buffer per frame, not to stop the game
            auto& slot = m_slots[m_num_buffers];
            slot = {};
            slot.size = m_native ? FRAME_BYTES * 2 : FRAME_BYTES;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = slot.size;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                    IID_PPV_ARGS(&slot.buffer))))
            {
                spdlog::error("[AFW] Pass recorder: no memory");
                m_slots = {};
                m_state = State::IDLE;
                return;
            }
            if (++m_num_buffers == (uint32_t)frames()) {
                m_state = State::ARMED;
            }
            break;
        }
        case State::ARMED:
            if (m_native ? std::chrono::steady_clock::now() >= m_start : go) {
                m_first_frame = frame;
                m_state = State::RECORDING;
                if (m_native) {
                    std::thread{[] { Beep(1200, 150); }}.detach();
                }
            }
            break;
        case State::RECORDING:
            if (frame < m_first_frame || frame >= m_first_frame + frames()) {
                m_wait = 0;
                m_state = State::FLUSHING;
            }
            break;
        case State::FLUSHING:
            if (++m_wait >= FLUSH_FRAMES) {
                if (m_writer.joinable()) {
                    m_writer.join();
                }
                m_state = State::WRITING;
                m_writer = std::thread{[this] { write(); }};
            }
            break;
        default:
            break;
        }
    }

    void write() {
        std::error_code ec{};
        std::filesystem::create_directories(m_folder, ec);
        const auto stamp = GetTickCount64() / 1000;
        bool ok = true;
        for (int i = 0; i < frames() && ok; ++i) {
            const auto& slot = m_slots[i];
            const auto path = m_folder / ("passes" + std::to_string(stamp) + "_" + std::to_string(i) + ".pas");
            FILE* file{};
            const uint8_t* data{};
            if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
                ok = false;
                break;
            }
            ok = SUCCEEDED(slot.buffer->Map(0, nullptr, (void**)&data));
            if (ok) {
                const FileHeader header{{'P', 'A', 'S', '1'}, m_first_frame + i, (m_native ? 1u : 0u) | (m_ghosting_fix ? 0u : 2u), (uint32_t)slot.images.size()};
                ok = fwrite(&header, sizeof(header), 1, file) == 1;
                for (const auto& image : slot.images) {
                    ok = ok && fwrite(&image, sizeof(image), 1, file) == 1;
                    for (uint32_t y = 0; y < image.height && ok && image.row_size != 0; ++y) {
                        ok = fwrite(data + image.offset + (size_t)y * image.pitch, image.row_size, 1, file) == 1;
                    }
                }
                const D3D12_RANGE nothing_written{};
                slot.buffer->Unmap(0, &nothing_written);
            }
            ok = fclose(file) == 0 && ok;
            spdlog::info("[AFW] Pass recorder: frame {}, {} pictures, {} left out, {}", m_first_frame + i, slot.images.size(), slot.left_out,
                ok ? "saved" : "FAILED to save");
        }
        m_slots = {};
        m_done = true;
        if (m_native) {
            Beep(ok ? 800 : 300, 700);
        }
        m_state = State::IDLE;
    }

    std::mutex m_mutex{};
    std::atomic<State> m_state{State::IDLE};
    std::atomic<bool> m_done{};
    std::filesystem::path m_folder{};
    std::chrono::steady_clock::time_point m_start{};
    bool m_native{};
    bool m_ghosting_fix{};
    int m_last_frame{-1};
    int m_first_frame{};
    int m_wait{};
    uint32_t m_num_buffers{};
    std::array<Slot, NUM_FRAMES> m_slots{};
    std::thread m_writer{};
};
}
