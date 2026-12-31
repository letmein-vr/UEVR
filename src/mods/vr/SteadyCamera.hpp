#pragma once
// Stalker 2 turns the view with the animated head: while sprinting, and with each shot. Firing also turns the aim itself to
// the side, and it stays there. At rest the character's breathing moves the camera by some millimetres. In a headset all of
// that is the world moving by itself. The aim that came out of the last update holds all real turning (head and stick), so
// whatever differs from it a little is one of these.
// Only while the head aims (VR::is_steady_camera_enabled): scenes, menus and the profile's IK arms have another camera.
// From optimumbox's UEVR fork, branch stalker2-quad-views.
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace uevr::steady_camera {
inline double turn_between(double from, double to) { return std::remainder(to - from, 360.0); }

// The view's yaw without the sway. A camera that goes its own way (a scene, a ladder) keeps it, without a jump in between.
inline double without_sway(double view, double aim) {
    constexpr double SWAY = 2.5, OWN_WAY = 6.0;
    const double off = turn_between(aim, view), size = std::fabs(off);
    if (!(size < OWN_WAY)) { return view; }
    const double left = size <= SWAY ? 0.0 : OWN_WAY * (size - SWAY) / (OWN_WAY - SWAY);
    return aim + std::copysign(left, off);
}

// The view's place without the breathing. It hangs on a slack of that length behind the game's: at rest it stands still, and
// on the way it follows without a jump. Asked again with the same place (the other eye), it answers the same.
class Place {
public:
    static constexpr double SLACK = 0.4, ELSEWHERE = 50.0; // Centimetres.

    // flat: hold the place on the floor too. Not with roomscale movement: there the character follows the head, and the slack
    // would swallow the head's own small moves.
    std::array<double, 3> steady(const std::array<double, 3>& game, bool flat) {
        double off = 0.0;
        if (m_held) {
            if (!flat) { (*m_held)[0] = game[0]; (*m_held)[1] = game[1]; }
            for (int i = 0; i < 3; ++i) { off += (game[i] - (*m_held)[i]) * (game[i] - (*m_held)[i]); }
            off = std::sqrt(off);
        }
        if (!m_held || !(off < ELSEWHERE)) { m_held = game; }
        else if (off > SLACK) { for (int i = 0; i < 3; ++i) { (*m_held)[i] = game[i] + ((*m_held)[i] - game[i]) * SLACK / off; } }
        return *m_held;
    }
    void forget() { m_held.reset(); }

private:
    std::optional<std::array<double, 3>> m_held{};
};

class Aim {
public:
    static constexpr double FIRING = 0.7, TURNING = 0.3, SHOWN = 0.1; // Seconds: how long after a shot, after the stick, after an update.

    // yaw: what the game wants now, before the head is added. Returns it without the recoil.
    double without_recoil(double yaw, bool shooting, bool stick, double now) {
        if (shooting) { m_fired = now; }
        if (stick) { m_turned = now; }
        const bool firing = m_fired && now - *m_fired < FIRING, turning = m_turned && now - *m_turned < TURNING;
        const bool known = m_out && now - m_at < SHOWN;
        // More than this in a frame is the game placing the player.
        if (!known || !firing || turning || std::fabs(turn_between(*m_out, yaw)) > 4.0) { return yaw; }
        return *m_out;
    }
    void came_out(double yaw, double now) { m_out = yaw; m_at = now; }
    std::optional<double> yaw(double now) const { return m_out && now - m_at < SHOWN ? m_out : std::nullopt; }

private:
    std::optional<double> m_out{}, m_fired{}, m_turned{};
    double m_at{};
};
}
