#pragma once
// OFXR-Bridge's Auto with 1x allowed: generated frames only while the game can not hold the headset's rate by itself. The bridge's own 1x costs
// the game that rate (it lets a frame begin only once the last one is delivered), so it never got out of generating. Here 1x means the way
// straight to SteamVR (HeadsetPath.hpp), and this decides when. Pure arithmetic; one thread feeds it, any may ask.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <deque>
#include <vector>

namespace uevr::quad_views {
class AutoStraight {
public:
    bool straight() const { return m_straight.load(std::memory_order_relaxed); }
    double kept() const { return m_kept; }       // The share of the headset's steps that got a frame, when it last gave up.
    double needed_ms() const { return m_needed; } // What nine of ten frames needed, when it last tried again.

    void begin_anew() { m_straight = true; m_turned = -1.0; m_pause = FIRST_PAUSE; m_frames.clear(); m_last = m_quiet = -1.0; }

    // After every wait for a frame. `now`: seconds. `waited_ms`: how long that wait took. `period_ms`: the headset's step. True: it changed its mind.
    bool frame(double now, double waited_ms, double period_ms) {
        const auto before = m_last;
        m_last = now;
        if (m_turned < 0.0) { m_turned = now; }
        const double took = (now - before) * 1000.0;
        if (before < 0.0 || took > STANDS_MS) { // Loading, a menu opening: says nothing about the rate. After a long one the game goes on loading for a while: 3 s were too few (2026-12-29, given up 6.5 s after the last one).
            m_frames.clear();
            if (before >= 0.0 && took > LOADS_MS) { m_quiet = now + LOADED; }
            return false;
        }
        if (now < m_quiet) { return false; }
        if (now - m_turned < SETTLES) { return false; }
        m_frames.push_back({now, took, (std::max)(0.0, took - waited_ms)});
        while (now - m_frames.front().at > WINDOW) { m_frames.pop_front(); }
        if (now - m_frames.front().at < WINDOW * 0.9) { return false; }
        if (straight()) {
            double all{};
            for (const auto& f : m_frames) { all += f.took; }
            m_kept = double(m_frames.size()) * period_ms / all;
            if (m_kept >= ENOUGH) { return false; }
            // Not for long this time either: wait longer before the next try.
            m_pause = now - m_turned < SHORT_SPELL && m_tried ? (std::min)(m_pause * 2.0, LONGEST_PAUSE) : FIRST_PAUSE;
            return turn(now, false);
        }
        if (now - m_turned < m_pause) { return false; }
        std::vector<double> work{};
        for (const auto& f : m_frames) { work.push_back(f.work); }
        const auto ninth = work.begin() + ptrdiff_t(work.size() * 9 / 10);
        std::nth_element(work.begin(), ninth, work.end());
        m_needed = *ninth;
        if (m_needed > period_ms * ROOM) { return false; }
        m_tried = true;
        return turn(now, true);
    }

private:
    // The bridge itself goes to its 1x after 2.5 s with a tenth to spare: this has to be sooner.
    static constexpr double WINDOW = 1.5, SETTLES = 0.4, STANDS_MS = 100.0, LOADS_MS = 500.0, LOADED = 15.0, ENOUGH = 0.90, ROOM = 0.92, FIRST_PAUSE = 2.0, LONGEST_PAUSE = 32.0, SHORT_SPELL = 10.0;
    struct Frame { double at, took, work; };

    bool turn(double now, bool straight) { m_straight = straight; m_turned = now; m_frames.clear(); return true; }

    std::atomic<bool> m_straight{true};
    bool m_tried{};
    std::deque<Frame> m_frames{};
    double m_last{-1.0}, m_turned{-1.0}, m_quiet{-1.0}, m_pause{FIRST_PAUSE}, m_kept{1.0}, m_needed{};
};
} // namespace uevr::quad_views
