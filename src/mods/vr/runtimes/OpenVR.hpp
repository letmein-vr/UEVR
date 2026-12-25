#pragma once

#include <deque>
#include <openvr.h>

#include "VRRuntime.hpp"
#include "../FrameLock.hpp"
#include "../SteamVrFrame.hpp"

namespace runtimes {
struct OpenVR final : public VRRuntime {

    virtual ~OpenVR() {
        this->destroy();
    }

    std::string_view name() const override {
        return "OpenVR";
    }

    VRRuntime::Type type() const override { 
        return VRRuntime::Type::OPENVR;
    }

    bool ready() const override {
        return VRRuntime::ready() && this->is_hmd_active && this->got_first_poses;

    }
    VRRuntime::Error synchronize_frame(
        std::optional<uint32_t> frame_count = std::nullopt,
        SyncFrameCallsite callsite = SyncFrameCallsite::Unknown) override;
    VRRuntime::Error update_poses(bool from_view_extensions = false, uint32_t frame_count = 0) override;
    VRRuntime::Error update_render_target_size() override;

    uint32_t get_width() const override;
    uint32_t get_height() const override;

    VRRuntime::Error consume_events(std::function<void(void*)> callback) override;
    VRRuntime::Error update_matrices(float nearz, float farz) override;

    void refresh_frame_controller_types();
    std::chrono::steady_clock::time_point last_frame_controller_refresh{};

    void destroy() override;

    void enqueue_render_poses(uint32_t frame_count) override;
    void enqueue_render_poses_unsafe(uint32_t frame_count);

    vr::HmdMatrix34_t get_hmd_pose(uint32_t frame_count) const {
        return this->pose_queue[frame_count % this->pose_queue.size()];
    }

    vr::HmdMatrix34_t get_current_hmd_pose() const {
        return this->pose_queue[internal_frame_count % this->pose_queue.size()];
    }

    vr::HmdMatrix34_t get_pose_for_submit();

    // What each lens shows; not usable before SteamVR was asked.
    uevr::quad_views::EyeLens get_eye_lens(uint32_t eye) const;

    // See FrameLock.hpp. All under pose_mtx.
    void choose_shown_frame(); // On the presenting thread, before anything asks which frame it shows.
    uevr::frame_lock::Queue frame_lock{};
    uint32_t waited_frame{};   // The frame that the newest answer of SteamVR is for.
    uint32_t submitted_frame{};
    float display_period{};
    std::array<uint64_t, 4> frames_by_lead{}; // None known, 0, 1, more.
    std::mutex wait_mtx{};

    void on_device_reset() override {
        std::unique_lock _{ this->pose_mtx };
    }

    bool is_depth_allowed() const override {
        return true;
    }

    bool is_hmd_active{false};
    bool was_hmd_active{true};

    uint32_t w{0};
    uint32_t h{0};

    vr::IVRSystem* hmd{nullptr};

    std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> real_render_poses;
    std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> real_game_poses;

    std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> render_poses;
    std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> game_poses;

    std::chrono::system_clock::time_point last_hmd_active_time{};

    std::array<vr::HmdMatrix34_t, 6> pose_queue{};

    vr::VRActionHandle_t pose_action{vr::k_ulInvalidActionHandle};
    vr::VRActionHandle_t grip_pose_action{vr::k_ulInvalidActionHandle};
    std::array<vr::InputPoseActionData_t, 2> controller_poses{};

    vr::TrackedDeviceIndex_t left_controller_index{vr::k_unTrackedDeviceIndexInvalid};
    vr::TrackedDeviceIndex_t right_controller_index{vr::k_unTrackedDeviceIndexInvalid};
    vr::VRInputValueHandle_t left_controller_handle{vr::k_ulInvalidInputValueHandle};
    vr::VRInputValueHandle_t right_controller_handle{vr::k_ulInvalidInputValueHandle};
};
}
