#pragma once
// XInputGetState for a gamepad that is not there searches Windows' device list, every time: 0.06 ms of the game's main thread each frame
// for everybody who plays without one. After "not connected" the same answer is given for a second before Windows is asked again.
#include <windows.h>
#include <Xinput.h>

#include <array>
#include <chrono>
#include <cstring>
#include <mutex>

namespace utility {
class MissingGamepad {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto ASK_AGAIN = std::chrono::seconds(1);

    template <typename Ask>
    uint32_t get_state(uint32_t user, XINPUT_STATE* state, Clock::time_point now, Ask&& ask) {
        if (user >= m_pads.size() || state == nullptr) { return ask(user, state); }
        auto& pad = m_pads[user];
        {
            std::scoped_lock _{m_mutex};
            if (pad.missing && now - pad.asked < ASK_AGAIN) {
                if (pad.writes) { *state = pad.left; }
                return ERROR_DEVICE_NOT_CONNECTED;
            }
        }
        const auto before = *state;
        const auto result = ask(user, state);
        std::scoped_lock _{m_mutex};
        pad.missing = result == ERROR_DEVICE_NOT_CONNECTED;
        pad.asked = now;
        // What the real call does to the caller's data without a gamepad is repeated as well.
        pad.writes = std::memcmp(&before, state, sizeof(before)) != 0;
        pad.left = *state;
        return result;
    }

private:
    struct Pad { bool missing{}, writes{}; Clock::time_point asked{}; XINPUT_STATE left{}; };
    std::array<Pad, XUSER_MAX_COUNT> m_pads{};
    std::mutex m_mutex{};
};
} // namespace utility
