#pragma once
// What eye-tracked quad views and the frame lock need from SteamVR when the game runs through OpenVR instead of OpenXR.
// Pure arithmetic apart from GazeSource; tested on its own (tests/QuadViewsTests.cpp).
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>

#include <openvr.h>

#include "HiddenArea.hpp"

namespace uevr::steamvr {
// What IVRSystem::GetProjectionRaw gives, as angles. Its "top" is the lower edge: it grows downwards.
inline quad_views::Lens lens_of(const std::array<float, 4>& raw) { return {raw[0], raw[1], raw[3], raw[2]}; }

// A gaze in SteamVR's own picture (-1 to 1, right and up) as tangents from straight ahead of that eye.
inline std::optional<quad_views::Point> gaze_tangents(float x, float y, const quad_views::Lens& lens) {
    if (!lens.usable() || !std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1.0f || std::fabs(y) > 1.0f) { return std::nullopt; }
    return quad_views::Point{lens.left + (x + 1) * 0.5f * (lens.right - lens.left), lens.down + (y + 1) * 0.5f * (lens.up - lens.down)};
}

// SteamVR's gaze for both eyes. The function is newer than the OpenVR version this project is built with, so the newer
// interface is asked for by name: the name fixes the order of its functions. Older SteamVR versions do not know it.
class GazeSource {
public:
    static constexpr const char* INTERFACE_NAME = "IVRSystem_026";
    static constexpr size_t GET_EYE_TRACKED_FOVEATION_CENTER = 35;

    std::optional<std::array<quad_views::Point, 2>> sample(const std::array<quad_views::Lens, 2>& lens) {
        const auto token = vr::VR_GetInitToken(); // Another one after SteamVR was left and entered again.
        if (token != m_token) { m_system = nullptr; m_token = token; m_asked = false; }
        if (!m_asked) {
            m_asked = true;
            auto error = vr::VRInitError_None;
            m_system = vr::VR_GetGenericInterface(INTERFACE_NAME, &error);
            if (error != vr::VRInitError_None) { m_system = nullptr; }
        }
        if (m_system == nullptr) { return std::nullopt; }
        vr::HmdVector2_t left{}, right{};
        using Get = bool(__thiscall*)(void*, vr::HmdVector2_t*, vr::HmdVector2_t*);
        if (!(*static_cast<Get**>(m_system))[GET_EYE_TRACKED_FOVEATION_CENTER](m_system, &left, &right)) { return std::nullopt; }
        const auto a = gaze_tangents(left.v[0], left.v[1], lens[0]), b = gaze_tangents(right.v[0], right.v[1], lens[1]);
        if (!a || !b) { return std::nullopt; }
        return std::array{*a, *b};
    }

    bool available() const { return m_system != nullptr; }

private:
    void* m_system{};
    uint32_t m_token{};
    bool m_asked{};
};

// Where a device will be `seconds` after the moment its pose is for, if it keeps moving as it does.
inline vr::TrackedDevicePose_t later(const vr::TrackedDevicePose_t& pose, float seconds) {
    auto out = pose;
    if (!pose.bPoseIsValid || !(seconds > 0)) { return out; }
    seconds = (std::min)(seconds, 0.04f);
    const auto& v = pose.vVelocity.v;
    const auto& w = pose.vAngularVelocity.v;
    auto& to = out.mDeviceToAbsoluteTracking.m;
    const auto& from = pose.mDeviceToAbsoluteTracking.m;
    for (int i = 0; i < 3; ++i) { if (std::isfinite(v[i])) { to[i][3] += v[i] * seconds; } }
    const float speed = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (!std::isfinite(speed) || speed < 1e-4f) { return out; }
    // Turn about the axis of rotation, in the room's own directions.
    const float x = w[0] / speed, y = w[1] / speed, z = w[2] / speed, s = std::sin(speed * seconds), c = std::cos(speed * seconds), t = 1 - c;
    const float turn[3][3]{{t * x * x + c, t * x * y - s * z, t * x * z + s * y}, {t * x * y + s * z, t * y * y + c, t * y * z - s * x},
        {t * x * z - s * y, t * y * z + s * x, t * z * z + c}};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) { to[i][j] = turn[i][0] * from[0][j] + turn[i][1] * from[1][j] + turn[i][2] * from[2][j]; }
    return out;
}

// SteamVR answers each wait with two sets of poses: for the frame about to be shown and for the one after it. The game
// starts frames ahead of the picture being shown, so each takes the pose for its own time. Nothing: not a frame we know.
inline std::optional<uint32_t> frames_ahead(uint32_t waited_frame, uint32_t frame) {
    const auto ahead = static_cast<int32_t>(frame - waited_frame);
    if (waited_frame == 0 || ahead < 0 || ahead > 4) { return std::nullopt; }
    return static_cast<uint32_t>(ahead);
}
inline vr::TrackedDevicePose_t pose_for(const vr::TrackedDevicePose_t& shown_next, const vr::TrackedDevicePose_t& one_after, uint32_t ahead, float period) {
    if (ahead == 0 || !one_after.bPoseIsValid) { return shown_next; }
    return later(one_after, float(ahead - 1) * period);
}
} // namespace uevr::steamvr
