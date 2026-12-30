#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>
#include <d3d12.h>
#include <spdlog/spdlog.h>

#include "PDAFWPlugin.h"
#include "d3d12/ComPtr.hpp"

// Saves a few consecutive frames of what AFW gets and makes, to look at its mistakes outside the game. Started from the
// menu; nothing runs or is allocated before that.
//
// One file per frame: FileHeader, FrameInfo, then per image an ImageHeader and its rows without padding.
namespace vrmod {
class AFWRecorder {
public:
    enum Image : uint32_t { COLOR, DEPTH, MOTION, WARPED, REPAIRED, VELOCITY, NUM_IMAGES };

    struct FrameInfo {
        int32_t eye{};
        int32_t frame{};
        uint32_t render_size[2]{};
        float jitter[2]{};
        float motion_scale[2]{};
        float ignore_motion_threshold{};
        uint32_t same_eye{};
        uint32_t mode{};
        uint32_t repaired{};
        double seconds{};
        CameraData camera[2]{};
        CameraDataMVCorrection camera_mv[2]{};
    };

    struct FileHeader {
        char magic[4]{'A', 'F', 'W', '1'};
        uint32_t info_size{sizeof(FrameInfo)};
        uint32_t num_images{NUM_IMAGES};
    };

    struct ImageHeader {
        uint32_t width{}; // 0 = not there
        uint32_t height{};
        uint32_t format{};
        uint32_t row_size{};
    };

    ~AFWRecorder() {
        if (m_writer.joinable()) {
            m_writer.join();
        }
    }

    // Any thread.
    void request(uint32_t takes = NUM_TAKES) {
        m_num_takes = takes;
        m_requested = true;
    }
    const char* status() const {
        switch (m_state.load()) {
        case State::COUNTDOWN: return "Starting in a few seconds, close the menu";
        case State::RECORDING:
        case State::FLUSHING:
        case State::WRITING: return "Recording";
        default: return m_takes_done.load() > 0 ? "Done" : "";
        }
    }

    // Once per frame, before the copies.
    void begin_frame(const FrameInfo& info, const std::filesystem::path& folder) {
        const auto now = std::chrono::steady_clock::now();

        if (m_requested.exchange(false) && m_state == State::IDLE) {
            m_folder = folder;
            m_takes_done = 0;
            m_prepared = 0;
            m_start = now + std::chrono::seconds{8};
            m_state = State::COUNTDOWN;
            spdlog::info("[AFW] Recorder: {} takes of {} frames to {}", m_num_takes.load(), NUM_FRAMES, m_folder.string());
        }

        switch (m_state.load()) {
        case State::COUNTDOWN:
            // The buffers are made ahead, one frame's worth at a time, so that a take does not start with a hitch.
            m_slot = m_prepared < NUM_FRAMES ? m_prepared++ : NUM_FRAMES;
            if (now >= m_start && m_slot == NUM_FRAMES) {
                m_slot = 0;
                m_state = State::RECORDING;
                beep(1200, 150);
            }
            break;
        case State::RECORDING:
            if (++m_slot == NUM_FRAMES) {
                m_wait = 0;
                m_state = State::FLUSHING;
            }
            break;
        case State::FLUSHING:
            if (++m_wait >= FLUSH_FRAMES) { // more than can be in flight on the GPU
                if (m_writer.joinable()) {
                    m_writer.join();
                }
                m_state = State::WRITING;
                m_writer = std::thread{[this] { write_take(); }};
            }
            break;
        default:
            break;
        }

        if (m_state == State::RECORDING) {
            auto& frame = m_frames[m_slot];
            frame.info = info;
            frame.info.seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
            for (auto& image : frame.images) {
                image.header = {};
            }
        }
    }

    bool is_recording() const { return m_state == State::RECORDING; }

    void set_repaired() {
        if (is_recording()) {
            m_frames[m_slot].info.repaired = 1;
        }
    }

    void copy(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, const TextureDesc& texture, Image index) {
        const bool recording = m_state == State::RECORDING;
        if ((!recording && m_state != State::COUNTDOWN) || m_slot >= NUM_FRAMES || device == nullptr || cmd_list == nullptr ||
            texture.pTexture == nullptr)
        {
            return;
        }

        auto& image = m_frames[m_slot].images[index];
        const auto desc = texture.pTexture->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT num_rows{};
        UINT64 row_size{};
        UINT64 size{};
        device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &num_rows, &row_size, &size); // plane 0 of a depth texture
        if (size == 0 || size == UINT64_MAX) {
            return;
        }

        if (image.buffer == nullptr || image.size < size) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = size;
            buffer.Height = 1;
            buffer.DepthOrArraySize = 1;
            buffer.MipLevels = 1;
            buffer.SampleDesc.Count = 1;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            image.buffer.Reset();
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(&image.buffer))))
            {
                spdlog::error("[AFW] Recorder: no memory for {} MB", size >> 20);
                return;
            }
            image.size = size;
        }

        if (!recording) {
            return;
        }

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = texture.pTexture;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = texture.initialState;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const bool has_barrier = (texture.initialState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
        if (has_barrier) {
            cmd_list->ResourceBarrier(1, &barrier);
        }

        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = image.buffer.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = texture.pTexture;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmd_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);

        if (has_barrier) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            cmd_list->ResourceBarrier(1, &barrier);
        }

        image.pitch = footprint.Footprint.RowPitch;
        image.header = {(uint32_t)desc.Width, num_rows, (uint32_t)desc.Format, (uint32_t)row_size};
    }

private:
    static constexpr uint32_t NUM_TAKES = 3;
    static constexpr uint32_t NUM_FRAMES = 8;
    static constexpr uint32_t FLUSH_FRAMES = 30;

    enum class State { IDLE, COUNTDOWN, RECORDING, FLUSHING, WRITING };

    struct SavedImage {
        d3d12::ComPtr<ID3D12Resource> buffer{};
        UINT64 size{};
        UINT pitch{};
        ImageHeader header{};
    };

    struct SavedFrame {
        FrameInfo info{};
        std::array<SavedImage, NUM_IMAGES> images{};
    };

    static void beep(DWORD frequency, DWORD ms) {
        std::thread{[=] { Beep(frequency, ms); }}.detach();
    }

    void write_take() {
        std::error_code ec{};
        std::filesystem::create_directories(m_folder, ec);
        const auto stamp = GetTickCount64() / 1000;
        bool ok = true;

        for (uint32_t i = 0; i < NUM_FRAMES && ok; ++i) {
            const auto path = m_folder / ("take" + std::to_string(stamp) + "_" + std::to_string(i) + ".afw");
            FILE* file{};
            if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
                ok = false;
                break;
            }

            const auto& frame = m_frames[i];
            const FileHeader header{};
            ok = fwrite(&header, sizeof(header), 1, file) == 1 && fwrite(&frame.info, sizeof(frame.info), 1, file) == 1;
            for (const auto& image : frame.images) {
                ok = ok && fwrite(&image.header, sizeof(image.header), 1, file) == 1;
                if (!ok || image.header.width == 0) {
                    continue;
                }

                const uint8_t* data{};
                if (FAILED(image.buffer->Map(0, nullptr, (void**)&data))) {
                    ok = false;
                    continue;
                }
                for (uint32_t y = 0; y < image.header.height && ok; ++y) {
                    ok = fwrite(data + (size_t)y * image.pitch, image.header.row_size, 1, file) == 1;
                }
                const D3D12_RANGE nothing_written{};
                image.buffer->Unmap(0, &nothing_written);
            }
            ok = fclose(file) == 0 && ok;
        }

        const auto done = ++m_takes_done;
        spdlog::info("[AFW] Recorder: take {} {}", done, ok ? "saved" : "FAILED to save");
        if (!ok || done >= m_num_takes) {
            for (auto& frame : m_frames) {
                frame = {};
            }
            Beep(ok ? 800 : 300, 700);
            m_state = State::IDLE;
            return;
        }

        m_start = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        m_state = State::COUNTDOWN;
    }

    std::atomic<bool> m_requested{false};
    std::atomic<State> m_state{State::IDLE};
    std::atomic<uint32_t> m_takes_done{0};
    std::atomic<uint32_t> m_num_takes{3};
    std::filesystem::path m_folder{};
    std::chrono::steady_clock::time_point m_start{};
    uint32_t m_prepared{};
    uint32_t m_slot{};
    uint32_t m_wait{};
    std::array<SavedFrame, NUM_FRAMES> m_frames{};
    std::thread m_writer{};
};
}
