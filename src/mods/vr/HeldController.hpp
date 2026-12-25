#pragma once
// A controller that is held moves a little all the time, one lying on a table does not. Aiming quietly for half a minute without
// a button is still using it.
#include <array>
#include <cmath>

namespace uevr::held_controller {
class Held {
public:
    static constexpr double MOVED = 0.003, TURNED = 0.0087; // Metres, and radians (half a degree): more than tracking noise.
    // True when it has moved this far since it last did, so slow drifting adds up too. The turn is a unit quaternion.
    bool moved(const std::array<double, 3>& place, const std::array<double, 4>& turn) {
        double sum{}, way{}, same{};
        for (int i = 0; i < 3; ++i) { sum += place[i]; way += (place[i] - m_place[i]) * (place[i] - m_place[i]); }
        for (int i = 0; i < 4; ++i) { sum += turn[i]; same += turn[i] * m_turn[i]; }
        if (!std::isfinite(sum)) { return false; }
        if (m_known && std::sqrt(way) < MOVED && 2.0 * std::acos(std::fmin(1.0, std::fabs(same))) < TURNED) { return false; }
        const bool before = m_known;
        m_place = place; m_turn = turn; m_known = true;
        return before;
    }
private:
    std::array<double, 3> m_place{}; std::array<double, 4> m_turn{}; bool m_known{};
};
} // namespace uevr::held_controller
