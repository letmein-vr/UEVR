#pragma once
// How much processor time a frame really costs. The time between frames also contains waiting for the GPU and the
// headset, and the engine moves work between threads, so this counts the cycles each thread ran, and the whole program.
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

namespace uevr::quad_views {
class CpuTimes {
public:
    enum Thread : size_t { GAME, RENDER, PRESENT, THREADS };
    struct Report { bool quad_views{}; uint64_t frames{}; double interval{}, process{}; std::array<double, THREADS> threads{}; }; // Milliseconds per frame.

    // Once per frame, on that thread.
    void tick(Thread which) {
        ULONG64 now{};
        if (!QueryThreadCycleTime(GetCurrentThread(), &now)) { return; }
        auto& slot = m_slots[which];
        const auto id = GetCurrentThreadId();
        if (slot.id == id) { slot.cycles.fetch_add(now - slot.last, std::memory_order_relaxed); slot.ticks.fetch_add(1, std::memory_order_relaxed); }
        slot.id = id;
        slot.last = now;
    }

    // On the presenting thread. A report every `seconds`, never over a stretch in which quad views were switched.
    std::optional<Report> present(bool quad_views, double seconds = 10) {
        tick(PRESENT);
        LARGE_INTEGER time{}, frequency{};
        ULONG64 process{};
        QueryPerformanceCounter(&time);
        QueryPerformanceFrequency(&frequency);
        QueryProcessCycleTime(GetCurrentProcess(), &process);
        const auto cycles = __rdtsc();
        const double elapsed = double(time.QuadPart - m_time) / double(frequency.QuadPart);
        std::optional<Report> report{};
        if (m_started && quad_views == m_quad_views) {
            ++m_frames;
            if (elapsed < seconds) { return std::nullopt; }
            const double per_ms = double(cycles - m_cycles) / (elapsed * 1000);
            report.emplace(Report{quad_views, m_frames, elapsed * 1000 / double(m_frames), double(process - m_process) / per_ms / double(m_frames)});
            for (size_t i = 0; i < THREADS; ++i) {
                const auto ticks = m_slots[i].ticks.load(std::memory_order_relaxed);
                report->threads[i] = ticks != 0 ? double(m_slots[i].cycles.load(std::memory_order_relaxed)) / per_ms / double(ticks) : 0;
            }
        }
        m_started = true;
        m_quad_views = quad_views;
        m_frames = 0;
        m_time = time.QuadPart;
        m_cycles = cycles;
        m_process = process;
        for (auto& slot : m_slots) { slot.cycles.store(0, std::memory_order_relaxed); slot.ticks.store(0, std::memory_order_relaxed); }
        return report;
    }

    static CpuTimes& get() { static CpuTimes times{}; return times; }

private:
    struct Slot { DWORD id{}; ULONG64 last{}; std::atomic<uint64_t> cycles{}, ticks{}; };
    std::array<Slot, THREADS> m_slots{};
    bool m_started{}, m_quad_views{};
    uint64_t m_frames{}, m_cycles{}, m_process{};
    int64_t m_time{};
};
} // namespace uevr::quad_views
