#pragma once
// How early each picture reaches the headset's software: when the frame was allowed to start, when it was handed over and when the
// graphics card had finished it, all in milliseconds before the moment it is meant to be seen. A game can run at the full rate and
// still be late: SteamVR counted 9.7 % of the pictures of 2026-12-25 as late at 90 a second.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace uevr::quad_views {
// Only counting, for the tests too. All times in nanoseconds of one clock.
class ArrivalCounts {
public:
    void waited(int64_t display, int64_t returned) {
        m_waits[m_next] = {display, returned};
        m_next = (m_next + 1) % m_waits.size();
    }
    // Finished: what the graphics card said, nothing if it did not say.
    void arrived(int64_t display, int64_t period, int64_t handed, std::optional<int64_t> finished) {
        if (display <= 0 || period <= 0) { return; }
        m_period = double(period) / 1e6;
        if (const auto start = started(display)) { m_start.push_back(double(display - *start) / 1e6); }
        m_handed.push_back(double(display - handed) / 1e6);
        if (finished) { m_finished.push_back(double(display - *finished) / 1e6); }
    }
    // When the frame meant for this moment was allowed to start.
    std::optional<int64_t> started(int64_t display) const {
        const auto start = std::find_if(m_waits.begin(), m_waits.end(), [&](const Wait& w) { return w.display == display; });
        return start != m_waits.end() ? std::optional{start->returned} : std::nullopt;
    }
    size_t frames() const { return m_handed.size(); }

    // And begins again.
    std::string text() {
        std::string out = std::to_string(m_handed.size()) + " frames of " + number(m_period) + " ms; before being seen, in the middle / worst tenth / worst hundredth:";
        out += " start " + three(m_start) + ", handed over " + three(m_handed) + ", finished " + three(m_finished) + " ms";
        for (const double limit : {1.0, 3.0, 5.0}) {
            const auto late = std::count_if(m_finished.begin(), m_finished.end(), [&](double v) { return v < limit; });
            out += "; less than " + number(limit) + " ms left: " + number(m_finished.empty() ? 0.0 : 100.0 * double(late) / double(m_finished.size())) + "%";
        }
        m_start.clear(); m_handed.clear(); m_finished.clear();
        return out;
    }

private:
    struct Wait { int64_t display{}, returned{}; };
    static std::string number(double v) { char b[32]{}; std::snprintf(b, sizeof(b), "%.1f", v); return b; }
    static std::string three(std::vector<double>& v) {
        if (v.empty()) { return "?"; }
        std::sort(v.begin(), v.end());
        return number(v[v.size() / 2]) + " / " + number(v[v.size() / 10]) + " / " + number(v[v.size() / 100]);
    }
    std::array<Wait, 16> m_waits{};
    size_t m_next{};
    double m_period{};
    std::vector<double> m_start{}, m_handed{}, m_finished{};
};
} // namespace uevr::quad_views
