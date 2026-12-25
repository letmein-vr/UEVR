#pragma once
// One fresh head position per frame, and every picture goes out with the position it was drawn from.
// The presenting thread learns which frame it shows from a tagged engine command. When the render thread cannot tag one it
// used to announce its frame at once, while the picture before it was still waiting to be shown: that picture went out with
// the next frame's position. Such frames now wait here until their own turn. Callers hold the lock on the frame data.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace uevr::frame_lock {
class Queue {
public:
    static constexpr size_t MOST = 3; // The render thread is never further ahead than this; older ones were never shown.

    // The render thread finished recording this frame and could not tag it.
    void recorded(uint32_t frame) {
        if (!m_waiting.empty() && frame == m_waiting.back()) { return; }
        if (!m_waiting.empty() && frame < m_waiting.back()) { m_waiting.clear(); } // The game's count started again.
        m_waiting.push_back(frame);
        while (m_waiting.size() > MOST) { m_waiting.pop_front(); }
        ++recorded_count;
    }

    // A tagged command says that this frame is being shown.
    void shown(uint32_t frame) {
        if (!m_waiting.empty() && frame + 1000 < m_waiting.front()) { m_waiting.clear(); }
        while (!m_waiting.empty() && m_waiting.front() <= frame) { m_waiting.pop_front(); }
        ++shown_count;
    }

    // Nothing was tagged for the picture being shown: it is the oldest that waits.
    std::optional<uint32_t> take() {
        if (m_waiting.empty()) { return std::nullopt; }
        const auto frame = m_waiting.front();
        m_waiting.pop_front();
        ++taken_count;
        return frame;
    }

    void clear() { m_waiting.clear(); }

    uint64_t recorded_count{}, shown_count{}, taken_count{};

private:
    std::deque<uint32_t> m_waiting{};
};

// When `frame` will be seen, counted from the newest frame the headset gave a time for. The old way added a step to a shared
// time for every frame and lost or doubled steps when the headset answered in between.
inline std::optional<int64_t> display_time(int64_t waited_time, int64_t period, uint32_t waited_frame, uint32_t frame) {
    const auto ahead = static_cast<int32_t>(frame - waited_frame);
    if (waited_time <= 1000 || period <= 0 || waited_frame == 0 || ahead < 0 || ahead > 4) { return std::nullopt; }
    return waited_time + ahead * period;
}

inline std::atomic<bool> g_wanted{true}; // Test command frame_lock 0/1.
inline std::atomic<uint64_t> g_kept_tags{};
}
