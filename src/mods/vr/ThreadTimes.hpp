#pragma once
// What fills the processor: every ten seconds, how long each of the program's threads really ran per frame. Waiting does not count.
// A thread of its own reads the figures; the game's threads only count frames.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <TlHelp32.h>
#include <intrin.h>
#include <spdlog/spdlog.h>

namespace uevr::quad_views {
class ThreadTimes {
public:
    static ThreadTimes& get() { static auto* const one = new ThreadTimes{}; return *one; } // Never taken down: its thread runs till the end.

    // Once per frame shown. warp: 0 = every view drawn in every frame.
    void frame(bool quad_views, int warp) {
        m_frames.fetch_add(1, std::memory_order_relaxed);
        m_state.store(quad_views ? 1 + warp : 0, std::memory_order_relaxed);
        if (!m_on.exchange(true)) { std::thread{[this] { watch(); }}.detach(); }
    }

    int state() const { return m_state.load(std::memory_order_relaxed); } // 0 quad views off, 1 on, more: with the frame warp.

    // Workers of one kind count as one: "Foreground Worker #3" and "#4" are both "Foreground Worker".
    static std::string kind(std::wstring_view name) {
        std::string out{};
        for (const auto c : name) { out += c < 128 ? char(c) : '?'; }
        while (!out.empty() && (isdigit((unsigned char)out.back()) || out.back() == '#' || out.back() == ' ' || out.back() == '_' || out.back() == '-')) { out.pop_back(); }
        return out.empty() ? "no name" : out;
    }

private:
    struct Seen { uint64_t cycles{}; std::string kind{}; };
    struct Sum { uint64_t cycles{}, most{}; uint32_t threads{}; };
    static constexpr auto EVERY = std::chrono::seconds(10);

    std::unordered_map<DWORD, Seen> look() {
        std::unordered_map<DWORD, Seen> out{};
        const auto all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (all == INVALID_HANDLE_VALUE) { return out; }
        THREADENTRY32 entry{sizeof(entry)};
        for (auto more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
            if (entry.th32OwnerProcessID != GetCurrentProcessId()) { continue; }
            const auto handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
            if (handle == nullptr) { continue; }
            ULONG64 cycles{};
            PWSTR name{};
            if (QueryThreadCycleTime(handle, &cycles)) {
                if (SUCCEEDED(GetThreadDescription(handle, &name)) && name != nullptr) { out[entry.th32ThreadID] = {cycles, kind(name)}; } else { out[entry.th32ThreadID] = {cycles, "no name"}; }
            }
            if (name != nullptr) { LocalFree(name); }
            CloseHandle(handle);
        }
        CloseHandle(all);
        return out;
    }

    void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR thread times");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            const auto state = m_state.load();
            const auto before = look();
            const auto frames = m_frames.load();
            const auto begun = std::chrono::steady_clock::now();
            const auto clock = __rdtsc();
            bool same = true;
            while (same && std::chrono::steady_clock::now() - begun < EVERY) { Sleep(250); same = m_state.load() == state; }
            if (!same) { continue; } // Quad views or the frame warp were switched: begin again.
            const auto after = look();
            const auto shown = m_frames.load() - frames;
            const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun).count();
            if (shown < 30) { continue; } // Loading.
            const double per_ms = double(__rdtsc() - clock) / took;
            std::map<std::string, Sum> sums{};
            uint64_t total{};
            for (const auto& [id, now] : after) {
                const auto it = before.find(id);
                const auto ran = now.cycles - (it != before.end() && it->second.cycles <= now.cycles ? it->second.cycles : 0);
                auto& sum = sums[now.kind];
                sum.cycles += ran; sum.most = (std::max)(sum.most, ran); ++sum.threads;
                total += ran;
            }
            std::vector<std::pair<std::string, Sum>> order{sums.begin(), sums.end()};
            std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second.cycles > b.second.cycles; });
            const double each = per_ms * double(shown);
            std::string text{};
            for (size_t i = 0; i < order.size() && i < 14; ++i) {
                const auto& [name, sum] = order[i];
                if (double(sum.cycles) / each < 0.05) { break; }
                text += sum.threads == 1 ? fmt::format("; {} {:.1f}", name, double(sum.cycles) / each)
                                         : fmt::format("; {} {:.1f} ({} threads, busiest {:.1f})", name, double(sum.cycles) / each, sum.threads, double(sum.most) / each);
            }
            const auto processors = (std::max)(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), DWORD{1});
            spdlog::info("[ThreadTimes] {}: {:.1f} ms between frames; the processor worked {:.1f} ms per frame on all threads, {:.0f}% of what it can{}",
                state == 0 ? "Quad views off" : state == 1 ? "Quad views, no frame warp" : fmt::format("Quad views with frame warp {}", state - 1), took / double(shown), double(total) / each,
                double(total) / per_ms / took / processors * 100, text);
        }
    }

    std::atomic<bool> m_on{};
    std::atomic<uint64_t> m_frames{};
    std::atomic<int> m_state{};
};
} // namespace uevr::quad_views
