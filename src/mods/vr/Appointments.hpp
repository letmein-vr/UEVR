#pragma once
#include <cstdint>

namespace uevr::quad_views {
// One appointment per step, never a burst to catch up. A hair short of the step, so that it can never be what holds the game under the
// headset's rate: a late frame's delay wears off again.
class Appointments {
public:
    // When the next frame may begin; not before now.
    int64_t next(int64_t now, int64_t step) {
        const auto at = m_next > now && m_next - now <= step ? m_next : now;
        m_next = at + step - step / 200;
        return at;
    }
    void forget() { m_next = 0; }

private:
    int64_t m_next{};
};
} // namespace uevr::quad_views
