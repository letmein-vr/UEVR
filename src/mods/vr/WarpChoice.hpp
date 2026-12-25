#pragma once
// Frame warp for quad views comes in two steps. SHARP draws both eyes' sharp areas and makes one eye's surroundings; FAST draws
// one eye and makes the other. This keeps SHARP while the headset's rate holds and takes FAST when it would not.
// Down at once, for a headset that misses its rate may halve it. Up only after a calm while, and later each time that fails.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

namespace uevr::quad_views {
// The card's working time out of Windows' counters, one pair per engine: this program's and everyone's. This program's may start
// again from nought or stand still in the middle of a game (seen 2026-12-24, 100 seconds in); then everyone's stands in for it.
class CardClock {
public:
    static constexpr size_t ENGINES = 64;
    void read(size_t engine, std::optional<double> ours, std::optional<double> all) {
        if (engine >= ENGINES) { return; }
        auto& e = m_engines[engine];
        e.step = {};
        const std::array<std::optional<double>, 2> now{ours, all};
        for (size_t i = 0; i < 2; ++i) {
            if (now[i] && e.last[i] && *now[i] > *e.last[i]) { e.step[i] = *now[i] - *e.last[i]; e.sum[i] += e.step[i]; }
            e.last[i] = now[i];
        }
    }
    void finish() { // After every engine was read.
        const auto& busiest = *std::max_element(m_engines.begin(), m_engines.end(), [](const Engine& a, const Engine& b) { return a.sum[1] < b.sum[1]; });
        m_ours_lately = m_ours_lately * 0.97 + busiest.step[0]; m_all_lately = m_all_lately * 0.97 + busiest.step[1];
        if (m_all_lately > 40 && m_ours_lately < m_all_lately * 0.1) { m_dead = true; } else if (m_ours_lately > m_all_lately * 0.4) { m_dead = false; }
        m_ours += busiest.step[m_dead]; m_all += busiest.step[1];
    }
    size_t busiest() const { return size_t(std::max_element(m_engines.begin(), m_engines.end(), [](const Engine& a, const Engine& b) { return a.sum[1] < b.sum[1]; }) - m_engines.begin()); }
    double ours() const { return m_ours; }
    double all() const { return m_all; }
    bool stands_in() const { return m_dead; }
private:
    struct Engine { std::array<std::optional<double>, 2> last{}; std::array<double, 2> step{}, sum{}; };
    std::array<Engine, ENGINES> m_engines{};
    double m_ours{}, m_all{}, m_ours_lately{}, m_all_lately{};
    bool m_dead{};
};

class WarpChoice {
public:
    enum class Why { LATE, FULL, ROOM };
    struct Change { bool sharp{}; Why why{}; double busy{}, limit{}, period{}; };

    static WarpChoice& get() { static WarpChoice choice{}; return choice; }
    bool sharp() const { return m_sharp.load(std::memory_order_relaxed); } // Any thread. The rest: the presenting thread.

    // Once a frame. `card_ms`: how long the graphics card has worked for this program so far, a number that only grows.
    std::optional<Change> frame(double now_ms, double card_ms, double period_ms) {
        const bool known = m_last_now > 0 && now_ms > m_last_now && card_ms >= m_last_card;
        const double took = now_ms - m_last_now, worked = card_ms - m_last_card;
        m_last_now = now_ms; m_last_card = card_ms;
        // Half its rate is what a headset may report once it has given up on the full one.
        if (period_ms > 17) { period_ms /= 2; } // No headset runs below 60.
        if (period_ms > 4 && period_ms < 17) { m_period = m_period > 0 ? (std::min)(m_period, period_ms) : period_ms; }
        const double period = m_period > 0 ? m_period : 1000.0 / 90;
        if (!known || took > PAUSE_MS) { forget(now_ms); return std::nullopt; } // Loading, or the game was away.
        if (m_settle > 0) { if (--m_settle == 0) { m_calm_since = now_ms; } return std::nullopt; } // Pictures of the step before are still on their way.

        m_late[m_at] = took > period * 1.35;
        m_worked[m_at] = worked;
        m_at = (m_at + 1) % WINDOW;
        m_seen = (std::min)(m_seen + 1, WINDOW);
        const auto late = std::count(m_late.begin(), m_late.end(), true);
        double busy{};
        for (const auto w : m_worked) { busy += w; }
        busy /= double(m_seen);
        const bool full_window = m_seen == WINDOW;
        const bool blind = busy < 0.1 * period; // No reading at all: only trying tells, and seldom.
        if (full_window && m_before > 0.3 * period && busy > 0.3 * period) { // What the other step costs here, learnt from the change.
            const double ratio = m_sharp ? busy / m_before : m_before / busy;
            if (std::isfinite(ratio)) { m_ratio = std::clamp(0.5 * (m_ratio + ratio), 1.1, 1.6); }
        }
        if (full_window) { m_before = 0; }
        if (late > 0) { m_calm_since = now_ms; }

        if (m_sharp) {
            if (now_ms - m_changed > STAYED_MS) { m_wait = WAIT_MS; }
            const bool missed = late >= LATE;
            if (!missed && !(full_window && busy > m_limit * period)) { return std::nullopt; }
            // The counter misses some of the card's work. Where the rate broke says how much of it there may be.
            if (missed && full_window && busy > 0.55 * period) { m_limit = std::clamp((std::min)(m_limit, busy / period - 0.03), 0.6, LIMIT); }
            if (now_ms - m_changed < FAILED_MS) { m_wait = (std::min)(m_wait * 2, WAIT_MAX_MS); }
            return change(false, missed ? Why::LATE : Why::FULL, busy, period, now_ms);
        }
        // A hitch that was no fault of the card's may have set the limit too low: it comes back slowly.
        if (now_ms - (std::max)(m_changed, m_raised) > RAISE_MS) { m_raised = now_ms; m_limit = (std::min)(LIMIT, m_limit + 0.03); }
        if (full_window && busy * m_ratio > (m_limit - 0.06) * period) { m_calm_since = now_ms; } // It must fit all the while, not just now.
        if (!full_window || now_ms - m_calm_since < (blind ? (std::max)(m_wait, BLIND_MS) : m_wait)) { return std::nullopt; }
        return change(true, Why::ROOM, busy, period, now_ms);
    }
    // Not in use: begins again with the fast one, which is safe anywhere.
    void reset() { m_sharp = false; m_last_now = 0; m_wait = WAIT_MS; m_before = 0; m_limit = LIMIT; m_settle = 0; m_changed = m_raised = 0; forget(0); }

private:
    static constexpr size_t WINDOW = 16;
    static constexpr int LATE = 3, SETTLE = 8;
    static constexpr double LIMIT = 0.76, BLIND_MS = 30000, PAUSE_MS = 150, WAIT_MS = 3000, WAIT_MAX_MS = 96000, FAILED_MS = 10000, STAYED_MS = 30000, RAISE_MS = 90000;
    void forget(double now) { m_late = {}; m_worked = {}; m_at = m_seen = 0; m_calm_since = now; }
    Change change(bool sharp, Why why, double busy, double period, double now) {
        const Change out{sharp, why, busy, m_limit * period, period};
        m_before = m_seen == WINDOW ? busy : 0;
        m_sharp = sharp; m_changed = now; m_settle = SETTLE;
        forget(now);
        return out;
    }
    std::atomic<bool> m_sharp{};
    double m_last_now{}, m_last_card{}, m_period{}, m_calm_since{}, m_changed{}, m_raised{}, m_wait{WAIT_MS}, m_before{}, m_ratio{1.27}, m_limit{LIMIT};
    std::array<bool, WINDOW> m_late{};
    std::array<double, WINDOW> m_worked{};
    size_t m_at{}, m_seen{};
    int m_settle{};
};
} // namespace uevr::quad_views
