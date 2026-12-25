#pragma once
// A test of about a minute, started from the menu with the headset on: the usual settings and one change at a time, in
// turns, to show what a frame waits for with the real headset software. Changes no setting: the getters ask here first.
#include "GpuProfiler.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace uevr::quad_views {
class SpeedTest {
public:
    using Clock = std::chrono::steady_clock;
    enum Call : size_t { WAIT_FRAME, BEGIN_FRAME, END_FRAME, WAIT_IMAGE, CALLS };
    struct Change { const char* name{}; bool skip_sleep{}; int sync{-1}, size{}, wide{}; bool fast_dlss{}, old_positions{}; };
    static constexpr std::array<Change, 6> CHANGES{{{"as set"}, {"no latency limiter", true}, {"headset wait early", false, 0}, {"old head positions", false, -1, 0, 0, false, true},
        {"smaller views 36/28", false, -1, 36, 28}, {"faster DLSS everywhere", false, -1, 0, 0, true}}};
    static constexpr int ROUNDS = 2, STEPS = ROUNDS * int(CHANGES.size() - 1) * 2 + 1; // As set, change, as set, change, ..., as set.
    static constexpr double DELAY = 8, SETTLE = 0.8, MEASURE = 1.7;                     // Seconds.
    static constexpr int change_of(int step) { return step % 2 == 0 ? 0 : 1 + (step / 2) % int(CHANGES.size() - 1); }

    struct Card { double game{}, all{}; }; // Milliseconds run so far.
    struct Result { double frame{}, slow{}, game{}, others{}, idle{}; std::array<double, CALLS> calls{}; int count{}; };

    // What to use instead of the settings now. The first entry, which changes nothing, when no test runs.
    const Change& now() const { return CHANGES[size_t(m_change.load(std::memory_order_relaxed))]; }
    bool running() const { return m_running.load(std::memory_order_relaxed); }
    void request() { m_requested.store(true); }

    // Adds the time a call into the headset software takes.
    class Timer {
    public:
        explicit Timer(Call call) : m_call{call}, m_start{Clock::now()} { GpuProfiler::get().mark(char('0' + int(call))); }
        ~Timer() { GpuProfiler::get().mark(char('a' + int(m_call))); get().m_calls[m_call].fetch_add(uint64_t(std::chrono::nanoseconds(Clock::now() - m_start).count()), std::memory_order_relaxed); }
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
    private:
        Call m_call; Clock::time_point m_start;
    };

    // Every frame on the presenting thread. card() is only asked at the ends of a measurement. True when the test is done.
    template <typename CardFn> bool frame(Clock::time_point time, CardFn&& card) {
        if (m_requested.exchange(false) && !running()) {
            m_results = {}; m_step = -1; m_start = time; m_measuring = false; m_running.store(true);
            set_text("The test starts in a few seconds. Close this menu, look at one spot and keep still for a minute.");
        }
        if (!running()) { return false; }
        const double at = std::chrono::duration<double>(time - m_start).count();
        if (m_step < 0) {
            if (at >= DELAY) { begin(0, time); }
            return false;
        }
        if (!m_measuring) {
            if (at < SETTLE) { return false; }
            m_measuring = true; m_from = m_last = time; m_card = card(); m_frames.clear();
            for (auto& c : m_calls) { c.store(0); }
            return false;
        }
        m_frames.push_back(std::chrono::duration<double, std::milli>(time - m_last).count());
        m_last = time;
        if (std::chrono::duration<double>(time - m_from).count() < MEASURE) { return false; }
        add(card());
        if (m_step + 1 < STEPS) { begin(m_step + 1, time); return false; }
        m_change.store(0);
        m_running.store(false);
        set_text(report());
        return true;
    }

    std::string text() const { std::scoped_lock _{m_mutex}; return m_text; }
    const std::array<Result, CHANGES.size()>& results() const { return m_results; }
    static SpeedTest& get() { static SpeedTest test{}; return test; }

private:
    void begin(int step, Clock::time_point time) { m_step = step; m_start = time; m_measuring = false; m_change.store(change_of(step)); }
    void add(const Card& card) {
        const double n = double(m_frames.size()), frame = std::chrono::duration<double, std::milli>(m_last - m_from).count() / n;
        std::sort(m_frames.begin(), m_frames.end());
        auto& r = m_results[size_t(change_of(m_step))];
        const double game = (card.game - m_card.game) / n, all = (std::max)((card.all - m_card.all) / n, game);
        r.frame += frame; r.slow += m_frames[m_frames.size() * 9 / 10]; r.game += game; r.others += all - game; r.idle += (std::max)(frame - all, 0.0);
        for (size_t i = 0; i < CALLS; ++i) { r.calls[i] += double(m_calls[i].load()) / 1e6 / n; }
        ++r.count;
    }
    std::string report() const {
        std::string out{"Milliseconds per frame (90 Hz needs 11.1)\n"};
        for (size_t i = 0; i < CHANGES.size(); ++i) {
            const auto& r = m_results[i]; const double n = (std::max)(r.count, 1); char line[400]{};
            std::snprintf(line, sizeof(line), "%s: %.2f, slowest tenth over %.2f | card: game %.2f, other programs %.2f, idle %.2f | waits: frame %.2f, begin %.2f, end %.2f, picture %.2f\n", CHANGES[i].name,
                r.frame / n, r.slow / n, r.game / n, r.others / n, r.idle / n, r.calls[0] / n, r.calls[1] / n, r.calls[2] / n, r.calls[3] / n);
            out += line;
        }
        return out;
    }
    void set_text(std::string text) { std::scoped_lock _{m_mutex}; m_text = std::move(text); }

    std::atomic<bool> m_requested{}, m_running{};
    std::atomic<int> m_change{};
    std::array<std::atomic<uint64_t>, CALLS> m_calls{};
    mutable std::mutex m_mutex{};
    std::string m_text{};
    // Presenting thread only.
    int m_step{-1};
    bool m_measuring{};
    Clock::time_point m_start{}, m_from{}, m_last{};
    Card m_card{};
    std::vector<double> m_frames{};
    std::array<Result, CHANGES.size()> m_results{};
};
} // namespace uevr::quad_views
