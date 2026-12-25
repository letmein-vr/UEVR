#pragma once
// Where the player looks, from the headset's own OpenXR runtime (XR_EXT_eye_gaze_interaction). One direction for both eyes,
// in the head's space. Without the extension, or with a headset that does not track the eyes, there is simply no gaze.
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>

#include <Windows.h>
#include <openxr/openxr.h>
#include <spdlog/spdlog.h>

#include "QuadViewGaze.hpp"

namespace uevr::quad_views {
class EyeGaze {
public:
    static EyeGaze& get() { static EyeGaze it{}; return it; }

    // Before the action set is attached: the runtime takes no actions after that. Never fails the caller.
    void add_to_set(XrInstance instance, XrSystemId system, XrActionSet set, bool enabled) {
        m_action = XR_NULL_HANDLE; m_space = XR_NULL_HANDLE; // Those of a session before went with it.
        { std::scoped_lock _{m_mutex}; m_sample.reset(); }
        if (!enabled) { SPDLOG_INFO("[EyeGaze] The OpenXR runtime does not offer eye tracking"); return; }
        // That layer has eye tracking of its own and takes part in the same bindings.
        if (GetModuleHandleW(L"CheekyOpenXRLayer.dll") != nullptr) { SPDLOG_INFO("[EyeGaze] Left to the gaze layer"); return; }
        XrSystemEyeGazeInteractionPropertiesEXT gaze{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES};
        properties.next = &gaze;
        if (XR_FAILED(xrGetSystemProperties(instance, system, &properties)) || !gaze.supportsEyeGazeInteraction) { SPDLOG_INFO("[EyeGaze] This headset does not track the eyes"); return; }
        XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
        info.actionType = XR_ACTION_TYPE_POSE_INPUT;
        strcpy_s(info.actionName, "eye_gaze");
        strcpy_s(info.localizedActionName, "Eye Gaze");
        XrAction action{XR_NULL_HANDLE};
        if (const auto result = xrCreateAction(set, &info, &action); XR_FAILED(result)) { SPDLOG_WARN("[EyeGaze] No action: {}", (int)result); return; }
        XrPath profile{XR_NULL_PATH}, pose{XR_NULL_PATH};
        xrStringToPath(instance, "/interaction_profiles/ext/eye_gaze_interaction", &profile);
        xrStringToPath(instance, "/user/eyes_ext/input/gaze_ext/pose", &pose);
        const XrActionSuggestedBinding binding{action, pose};
        XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = profile;
        suggested.countSuggestedBindings = 1;
        suggested.suggestedBindings = &binding;
        if (const auto result = xrSuggestInteractionProfileBindings(instance, &suggested); XR_FAILED(result)) { SPDLOG_WARN("[EyeGaze] No binding: {}", (int)result); return; }
        m_action = action;
    }

    void after_attach(XrSession session) {
        if (m_action == XR_NULL_HANDLE) { return; }
        XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        info.action = m_action;
        info.poseInActionSpace.orientation.w = 1.0f;
        XrSpace space{XR_NULL_HANDLE};
        const auto result = xrCreateActionSpace(session, &info, &space);
        if (XR_SUCCEEDED(result)) { m_space = space; }
        SPDLOG_INFO("[EyeGaze] {}", XR_SUCCEEDED(result) ? "Ready" : "No space for the gaze");
    }

    // Once per frame, after the eyes were located in the head's space.
    void locate(XrSpace head, XrTime time, const XrQuaternionf& left, const XrQuaternionf& right) {
        const auto space = m_space.load();
        if (space == XR_NULL_HANDLE) { return; }
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags WANTED = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        std::optional<std::array<Point, 2>> made{};
        if (XR_SUCCEEDED(xrLocateSpace(space, head, time, &at)) && (at.locationFlags & WANTED) == WANTED) {
            const auto l = direction_tangents(at.pose.orientation, left), r = direction_tangents(at.pose.orientation, right);
            if (l && r) { made = {*l, *r}; }
        }
        std::scoped_lock _{m_mutex};
        m_sample = made;
        m_when = GetTickCount64();
    }

    void stop() { m_space = XR_NULL_HANDLE; m_action = XR_NULL_HANDLE; std::scoped_lock _{m_mutex}; m_sample.reset(); }

    std::optional<std::array<Point, 2>> sample() {
        std::scoped_lock _{m_mutex};
        return GetTickCount64() - m_when < 100 ? m_sample : std::nullopt;
    }

private:
    std::atomic<XrAction> m_action{XR_NULL_HANDLE};
    std::atomic<XrSpace> m_space{XR_NULL_HANDLE};
    std::mutex m_mutex{};
    std::optional<std::array<Point, 2>> m_sample{};
    uint64_t m_when{};
};
} // namespace uevr::quad_views
