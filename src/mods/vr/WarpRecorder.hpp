#pragma once
// Records what the frame warp works with, so that it can be done again without the game (tests/WarpReplay.cpp) and compared
// with the picture the same eye really gets one frame later. The idea of recording a warp's inputs and scoring a replay against
// the next drawn frame is from Dishonored-VR (github.com/VR-Stereo-Hub/Dishonored-VR, `afw dump` and afw-replay); no code of it.
//
// Nothing may disturb the movement being recorded: the frames are kept in the graphics card's memory, which costs a fraction of
// a millisecond each, and a thread of its own writes them to the disk afterwards. The memory is taken a second before.
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "QuadViews.hpp"

namespace uevr::quad_views {
struct RecordedPart { uint32_t what{}, x{}, y{}, w{}, h{}, format{}, pitch{}; uint64_t offset{}; }; // what: 0 picture, 1 depth, 2 movement, 3 the made picture.
struct RecordedFrame {
    static constexpr uint32_t MAGIC = 0x31505257; // "WRP1"
    uint32_t magic{MAGIC}, size{sizeof(RecordedFrame)}, burst{}, index{}, grid_w{}, grid_h{}, grid_format{}, parts{};
    std::array<ViewSize, 2> depth{}; // Texels of the outer and the inner view's.
    uint64_t bytes{};
    double seconds{};
    std::array<RecordedPart, 10> part{};
    DrawnFrame frame{};
};
static_assert(std::is_trivially_copyable_v<RecordedFrame>);

class WarpRecorder {
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    using Clock = std::chrono::steady_clock;
public:
    static constexpr uint32_t BURSTS = 2, FRAMES = 12, KEPT = 3;
    static constexpr auto READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static constexpr uint64_t DISK_LEFT = 15ull << 30, CARD_LEFT = 1ull << 30;
    static WarpRecorder& get() { static WarpRecorder one{}; return one; }
    ~WarpRecorder() { if (m_writer.joinable()) { m_writer.join(); } }

    // `usual`, or the folder named in warp_recordings_folder.txt there: they are large.
    static std::filesystem::path root(const std::filesystem::path& usual) {
        std::string line{};
        if (std::ifstream file{usual / "warp_recordings_folder.txt"}; file && std::getline(file, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
            if (!line.empty()) { return line; }
        }
        return usual / "warp_recordings";
    }
    // Any thread. The first burst begins after `delay`, the next ones three seconds apart.
    bool request(const std::filesystem::path& all, std::chrono::milliseconds delay) {
        std::scoped_lock lock{m_mutex};
        if (m_state != State::idle) { return false; }
        std::error_code ec{};
        size_t kept{};
        for (std::filesystem::directory_iterator it{all, ec}, end{}; !ec && it != end; it.increment(ec)) { std::error_code e{}; kept += it->is_directory(e); }
        if (kept >= KEPT) { m_text = "not recorded: there are " + std::to_string(kept) + " recordings already"; return false; }
        SYSTEMTIME t{}; GetLocalTime(&t);
        char name[48];
        std::snprintf(name, sizeof(name), "warp-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        auto folder = all / name;
        m_folder = std::move(folder); m_delay = delay; m_state = State::wanted; m_text = "waiting for the frame warp";
        return true;
    }
    bool busy() const { std::scoped_lock lock{m_mutex}; return m_state != State::idle; }
    std::string text() const { std::scoped_lock lock{m_mutex}; return m_text; }

    // At the end of the warp's own commands; all in state READ. `eye`: the one that was drawn.
    void frame(ID3D12GraphicsCommandList* list, ID3D12Resource* grid, ID3D12Resource* depths, ID3D12Resource* moves, ID3D12Resource* made, const DrawnFrame& drawn, const std::array<ViewSize, 2>& sizes) {
        std::scoped_lock lock{m_mutex};
        if (m_state == State::idle || m_state == State::writing || !drawn.eye) { return; }
        const auto now = Clock::now();
        const auto pictures = grid->GetDesc();
        if (m_state == State::wanted) { if (!start(list, pictures, drawn, sizes)) { m_state = State::idle; } else { m_begin = now + (std::max)(m_delay, std::chrono::milliseconds{1000}); m_state = State::recording; } return; }
        if (now < m_begin) { return; }
        if (m_done.size() == BURSTS * FRAMES) {
            // The card is long done with the last of them by then.
            if (now - m_last < std::chrono::seconds{2}) { return; }
            m_state = State::writing; m_text = "writing";
            if (m_writer.joinable()) { m_writer.join(); }
            m_writer = std::thread{[this] { write(); }};
            return;
        }
        const uint32_t index = uint32_t(m_done.size()) % FRAMES, burst = uint32_t(m_done.size()) / FRAMES;
        RecordedFrame f = layout(pictures, drawn, sizes, index + 1 == FRAMES);
        if (f.bytes > m_slot) { m_text = "stopped: the picture's size changed"; m_done.clear(); m_buffer.Reset(); m_state = State::idle; return; }
        f.burst = burst; f.index = index; f.seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
        const std::array<ID3D12Resource*, 4> from{grid, depths, moves, made};
        const uint32_t column = (*drawn.eye & 1) * drawn.layout.column();
        turn(list, from, READ, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (uint32_t i = 0; i < f.parts; ++i) {
            const auto& p = f.part[i];
            const uint32_t x = p.x + (p.what == 3 ? 0 : column);
            D3D12_TEXTURE_COPY_LOCATION to{m_buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src{from[p.what], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.PlacedFootprint = {m_slot * m_done.size() + p.offset, {DXGI_FORMAT(p.format), p.w, p.h, 1, p.pitch}};
            const D3D12_BOX box{x, p.y, 0, x + p.w, p.y + p.h, 1};
            list->CopyTextureRegion(&to, 0, 0, 0, &src, &box);
        }
        turn(list, from, D3D12_RESOURCE_STATE_COPY_SOURCE, READ);
        m_done.push_back(f);
        m_last = now;
        m_text = "recorded " + std::to_string(m_done.size()) + " of " + std::to_string(BURSTS * FRAMES);
        if (index + 1 == FRAMES) { m_begin = now + std::chrono::seconds{m_done.size() == BURSTS * FRAMES ? 0 : 3}; }
    }

private:
    enum class State { idle, wanted, recording, writing };
    static uint32_t bytes_of(DXGI_FORMAT format) {
        switch (format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
        default: return 4; // Depth and every picture of 8 or 10 bits.
        }
    }
    static RecordedFrame layout(const D3D12_RESOURCE_DESC& pictures, const DrawnFrame& drawn, const std::array<ViewSize, 2>& sizes, bool with_made) {
        RecordedFrame f{};
        f.grid_w = uint32_t(pictures.Width); f.grid_h = pictures.Height; f.grid_format = uint32_t(pictures.Format); f.depth = sizes; f.frame = drawn;
        const auto add = [&](uint32_t what, uint32_t x, uint32_t y, uint32_t w, uint32_t h, DXGI_FORMAT format) {
            const uint32_t pitch = (w * bytes_of(format) + 255) & ~255u;
            f.part[f.parts++] = {what, x, y, w, h, uint32_t(format), pitch, f.bytes};
            f.bytes = (f.bytes + uint64_t(pitch) * h + 511) & ~511ull;
        };
        const auto& l = drawn.layout;
        const uint32_t inner = uint32_t(l.rect(view_of(0, true)).y);
        add(0, 0, 0, l.column(), l.target_h(), pictures.Format);
        for (uint32_t i = 0; i < 2; ++i) {
            const auto format = i == 0 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
            add(1 + i, 0, 0, sizes[0].w, sizes[0].h, format);
            if (sizes[1].w != 0) { add(1 + i, 0, inner, sizes[1].w, sizes[1].h, format); }
        }
        add(1, 0, pictures.Height, 4, 1, DXGI_FORMAT_R32_FLOAT); // The shake, in the last row.
        if (with_made) { add(3, 0, 0, l.column(), l.target_h(), pictures.Format); }
        return f;
    }
    bool start(ID3D12GraphicsCommandList* list, const D3D12_RESOURCE_DESC& pictures, const DrawnFrame& drawn, const std::array<ViewSize, 2>& sizes) {
        if (sizes[0].w == 0) { m_text = "no depth yet"; return false; }
        m_slot = (layout(pictures, drawn, sizes, true).bytes + 0xffff) & ~0xffffull;
        const uint64_t all = m_slot * BURSTS * FRAMES;
        std::error_code ec{};
        std::filesystem::create_directories(m_folder, ec);
        const auto space = std::filesystem::space(m_folder, ec);
        if (ec || space.available < all + DISK_LEFT) { m_text = "not enough room on the disk"; return false; }
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&m_device)))) { return false; }
        ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter3> adapter; DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(m_device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
            FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)) || memory.CurrentUsage + all + CARD_LEFT > memory.Budget) { m_text = "not enough free graphics memory"; return false; }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const auto desc = buffer(all);
        if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_buffer)))) { m_text = "no graphics memory"; return false; }
        m_done.clear(); m_done.reserve(BURSTS * FRAMES);
        m_text = "about to record";
        return true;
    }
    static D3D12_RESOURCE_DESC buffer(uint64_t bytes) { return {D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}; }
    static void turn(ID3D12GraphicsCommandList* list, const std::array<ID3D12Resource*, 4>& all, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        std::array<D3D12_RESOURCE_BARRIER, 4> barriers{};
        for (size_t i = 0; i < all.size(); ++i) { barriers[i].Transition = {all[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}; }
        list->ResourceBarrier(UINT(barriers.size()), barriers.data());
    }
    // On its own thread and its own queue: frame() leaves everything alone while the state is `writing`.
    void write() {
        ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence; ComPtr<ID3D12Resource> near_by;
        const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_COPY};
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const auto size = buffer(m_slot);
        void* data{};
        bool good = SUCCEEDED(m_device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) && SUCCEEDED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator))) &&
            SUCCEEDED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close()) && SUCCEEDED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
            SUCCEEDED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &size, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&near_by))) && SUCCEEDED(near_by->Map(0, nullptr, &data));
        for (uint32_t i = 0; good && i < m_done.size(); ++i) {
            const auto& f = m_done[i];
            good = SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr));
            if (!good) { break; }
            list->CopyBufferRegion(near_by.Get(), 0, m_buffer.Get(), m_slot * i, f.bytes);
            good = SUCCEEDED(list->Close());
            if (!good) { break; }
            ID3D12CommandList* const lists[]{list.Get()};
            queue->ExecuteCommandLists(1, lists);
            good = SUCCEEDED(queue->Signal(fence.Get(), i + 1)) && SUCCEEDED(fence->SetEventOnCompletion(i + 1, nullptr)) && SUCCEEDED(m_device->GetDeviceRemovedReason());
            if (!good) { break; }
            char name[32];
            std::snprintf(name, sizeof(name), "f%03u.bin", i);
            FILE* file{};
            good = _wfopen_s(&file, (m_folder / name).c_str(), L"wb") == 0 && file != nullptr;
            if (!good) { break; }
            good = std::fwrite(&f, sizeof(f), 1, file) == 1 && std::fwrite(data, 1, size_t(f.bytes), file) == f.bytes;
            good = std::fclose(file) == 0 && good;
        }
        std::scoped_lock lock{m_mutex};
        m_text = (good ? "done: " : "failed: ") + m_folder.string();
        m_buffer.Reset(); m_device.Reset(); m_done.clear();
        m_state = State::idle;
    }

    mutable std::mutex m_mutex{};
    State m_state{State::idle};
    std::filesystem::path m_folder{};
    std::chrono::milliseconds m_delay{};
    Clock::time_point m_begin{}, m_last{};
    std::string m_text{};
    ComPtr<ID3D12Device> m_device{};
    ComPtr<ID3D12Resource> m_buffer{};
    uint64_t m_slot{};
    std::vector<RecordedFrame> m_done{};
    std::thread m_writer{};
};
} // namespace uevr::quad_views
