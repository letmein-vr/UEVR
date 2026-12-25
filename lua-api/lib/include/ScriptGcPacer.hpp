#pragma once
#include <cstddef>
#include <cstdint>

// When to clean up a script's memory step by step. A finished clean-up rests until the memory has grown by a quarter and a
// megabyte, or until many frames have passed: without that rest it starts over at once, and takes its whole time budget in
// every frame although there is next to nothing to find.
class ScriptGcPacer {
public:
    static constexpr uint32_t LONGEST_REST = 300; // Frames. Script objects may hold things that the count does not include.
    // Once a frame, with the memory in use. True: do some of the work now.
    bool due(size_t used_kb) {
        if (!m_working && ++m_rested < LONGEST_REST && used_kb < m_start_at) { return false; }
        m_working = true;
        return true;
    }
    // How much of the time budget to use in this frame. A clean-up is in no hurry: spread thinly it is not felt in any single
    // frame. Only when the memory keeps growing meanwhile does it speed up, to all of the budget at half as much again.
    double share(size_t used_kb) const {
        if (m_start_at == 0) { return 1.0; }
        const double over = double(used_kb) / double(m_start_at) - 1.0;
        return over <= CALM_UNTIL ? CALM : over >= HURRY_FROM ? 1.0 : CALM + (1.0 - CALM) * (over - CALM_UNTIL) / (HURRY_FROM - CALM_UNTIL);
    }
    static constexpr double CALM = 0.3, CALM_UNTIL = 0.1, HURRY_FROM = 0.5;
    void finished(size_t used_kb) {
        m_working = false;
        m_rested = 0;
        m_start_at = used_kb + used_kb / 4 + 1024;
    }

private:
    size_t m_start_at{};
    uint32_t m_rested{};
    bool m_working{};
};
