#pragma once
// FrameArrival.hpp's counting, fed from the real frames. A thread of its own waits for the graphics card, never one of the game's.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#include <d3d12.h>
#include <spdlog/spdlog.h>
#include <wrl/client.h>

#include "FrameArrival.hpp"

namespace uevr::quad_views {
class FrameArrivalWatch {
public:
    static FrameArrivalWatch& get() { static auto* watch = new FrameArrivalWatch; return *watch; } // Never destroyed: its thread may still run.

    static int64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    void waited(int64_t display) {
        const auto at = now();
        std::scoped_lock _{m_mutex};
        m_counts.waited(display, at);
    }

    // After the last work of a frame went to this queue, and before the headset's software gets it.
    void handed(ID3D12Device* device, ID3D12CommandQueue* queue, int64_t display, int64_t period) {
        const auto at = now();
        if (device == nullptr || queue == nullptr || display <= 0) { return; }
        std::scoped_lock _{m_mutex};
        if (m_device.Get() != device) { // Also the first time.
            m_fence.Reset();
            m_device = device;
            m_value = 0;
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) { return; }
        }
        if (m_fence == nullptr || m_open.size() > 8 || FAILED(queue->Signal(m_fence.Get(), ++m_value))) { return; }
        m_open.push_back({m_fence, m_value, display, period, at});
        if (!m_running) { m_running = true; std::thread{[this] { run(); }}.detach(); }
        m_wake.notify_one();
    }

    // Every single frame into a file as well, to lay beside SteamVR's own record. Only for measuring, up to about an hour. Times in ns.
    void record(const std::filesystem::path& file) {
        std::scoped_lock _{m_mutex};
        if (m_file != nullptr || _wfopen_s(&m_file, file.c_str(), L"w") != 0) { m_file = nullptr; return; }
        std::fputs("display,period,started,handed,finished\n", m_file);
        SPDLOG_INFO("[FrameArrival] Every frame is written to a file");
    }

    // Writes down what was counted since the last line, for measuring in short turns.
    void report_now() {
        std::string text{};
        { std::scoped_lock _{m_mutex}; if (m_counts.frames() == 0) { return; } m_told = std::chrono::steady_clock::now(); text = m_counts.text(); }
        SPDLOG_INFO("[FrameArrival] {}", text);
    }

private:
    struct Open { Microsoft::WRL::ComPtr<ID3D12Fence> fence{}; uint64_t value{}; int64_t display{}, period{}, handed{}; };

    void run() {
        SetThreadDescription(GetCurrentThread(), L"UEVR frame arrival");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); // Asleep nearly always; a late wake-up would count as a late frame.
        const auto event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (;;) {
            Open next{};
            {
                std::unique_lock lock{m_mutex};
                m_wake.wait(lock, [this] { return !m_open.empty(); });
                next = m_open.front();
            }
            std::optional<int64_t> finished{};
            if (SUCCEEDED(next.fence->SetEventOnCompletion(next.value, event)) && WaitForSingleObject(event, 1000) == WAIT_OBJECT_0) { finished = now(); }
            std::string text{};
            {
                std::scoped_lock _{m_mutex};
                m_open.pop_front();
                m_counts.arrived(next.display, next.period, next.handed, finished);
                if (m_file != nullptr && m_rows < 400000) {
                    std::fprintf(m_file, "%lld,%lld,%lld,%lld,%lld\n", next.display, next.period, m_counts.started(next.display).value_or(0), next.handed, finished.value_or(0));
                    if (++m_rows % 90 == 0) { std::fflush(m_file); }
                }
                if (std::chrono::steady_clock::now() - m_told > std::chrono::seconds{10}) { m_told = std::chrono::steady_clock::now(); text = m_counts.text(); }
            }
            if (!text.empty()) { SPDLOG_INFO("[FrameArrival] {}", text); }
        }
    }

    std::mutex m_mutex{};
    std::condition_variable m_wake{};
    std::deque<Open> m_open{};
    ArrivalCounts m_counts{};
    std::chrono::steady_clock::time_point m_told{std::chrono::steady_clock::now()};
    Microsoft::WRL::ComPtr<ID3D12Device> m_device{};
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence{};
    uint64_t m_value{};
    std::FILE* m_file{};
    uint32_t m_rows{};
    bool m_running{};
};
} // namespace uevr::quad_views
