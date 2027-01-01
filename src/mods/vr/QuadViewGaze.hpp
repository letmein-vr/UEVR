#pragma once
// Where each eye looks, from the CheekyFoveatedDLSS OpenXR layer when it is installed. Its ABI 4, laid out
// as in that project's shared/cheeky_gaze_abi.h. The layer copies into our buffer and keeps nothing of ours.
#include <atomic>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

#include "QuadViews.hpp"

namespace uevr::quad_views {
struct GazeLayerView {
    uint32_t size, index, flags, array_index;
    float center_u, center_v;
    int32_t rect_x, rect_y;
    uint32_t rect_w, rect_h;
    uint64_t resource, swapchain;
    float jump_u, jump_v;
    float fov_left, fov_right, fov_up, fov_down;
    float forward_u, forward_v;
};
struct GazeLayerSnapshot {
    uint32_t abi, size, status, view_count;
    uint64_t sequence, published_qpc;
    int64_t display_time, sample_time;
    uint64_t session_generation, swapchain_generation;
    char runtime[128];
    GazeLayerView views[2];
};
static_assert(sizeof(GazeLayerView) == 88 && sizeof(GazeLayerSnapshot) == 368);

// Test runs only: a made-up gaze for both eyes, in thousandths of a tangent (x right, y up). OFF: the eye tracker's.
inline constexpr int32_t TEST_GAZE_OFF = 1 << 30;
inline std::atomic<int32_t> g_test_gaze_x{TEST_GAZE_OFF}, g_test_gaze_y{0};
inline std::atomic<bool> g_test_gaze_wander{}; // With gaze_x set: moves all the time, as real eyes do.
inline std::atomic<bool> g_share_light{}; // As set in the menu: inner views use their outer view's light caches. See Stalker2QuadCode.hpp, LightCaches.
inline std::atomic<bool> g_test_merge_culling{true};
inline std::atomic<bool> g_test_merge_materials{true}; // One run of each Nanite material for all views, see MaterialTwins.hpp.
inline std::atomic<bool> g_test_share_fog_light{true};
inline std::atomic<bool> g_test_share_casters{true};
inline std::atomic<bool> g_test_share_sun{true}; // One set of sun shadows for both eyes.
// Our last step on the game's queue: 0 never, 1 while the desktop window shows no picture. With one it must not: a window's image
// may only be drawn into on the queue that presents it, else Windows takes the device away.
inline std::atomic<int> g_test_games_queue{0};
inline std::atomic<bool> g_test_one_shadow_pass{false}; // Shadow maps drawn in one pass instead of two. Off: not measured with a scope up yet.
inline std::atomic<bool> g_test_side_reflections{true}; // Reflections on the card's compute queue.
inline std::atomic<bool> g_test_hair_once{true}; // The hair's round of lights does not draw the ordinary sun shadow again.
inline std::atomic<bool> g_test_outer_lumen{true};   // The outer views get cheaper indirect light.
inline std::atomic<bool> g_test_outer_probes{true};  // Outer views drawn small get their light probes closer together.
inline std::atomic<bool> g_test_main_queue{true};     // Fog and the sun's shadow mask stay off the compute queue.
inline std::atomic<int> g_test_frame_warp{-1}; // Two views a frame, the rest made from them: 0 off, 1 all but one outer view, 2 one eye only, -1 as set in the menu.
inline std::atomic<bool> g_warp_automatic{}; // WarpChoice.hpp chooses between 1 and 2.
inline std::atomic<int> g_test_warp_tint{0}; // 1: colours the made eye by where its pixels came from. 2: by what moves by itself. -1: without the rule for plants near by.
inline std::atomic<bool> g_test_lost_root{}; // As when the commands were looked for in the wrong place.
inline std::atomic<int> g_test_skip_post{-1}; // Leaves out post-process materials: bit by bit in the order of the log. -1: as built.
inline std::atomic<int> g_test_local_exposure{-1};
inline std::atomic<bool> g_test_steady{true}; // The camera without sway and recoil.
inline std::atomic<bool> g_test_carried{true}; // What the player carries is known to go along.
inline std::atomic<bool> g_test_right_movement{true}; // DLSS gets the corrected movement.
inline std::atomic<int> g_test_shake_sign{1}, g_test_move_lag{0}, g_test_move_sign{1}, g_test_move_trace{0};
inline std::atomic<uint32_t> g_last_presented{}; // UEVR's number of the last picture presented.
inline std::atomic<bool> g_test_seen_materials{true}; // Nanite shades only materials that some view may see.
inline std::atomic<bool> g_test_spread_sky{true};     // The sky light's cube map is drawn one face a frame.
inline std::atomic<bool> g_test_inner_skip{true}; // Objects outside the inner views are left out of their draws (InnerSkip.hpp).
inline std::atomic<bool> g_test_one_depth_list{true}; // The depth pass is recorded in one command list.
inline std::atomic<bool> g_test_lens_mask{true}; // The area the lenses hide is not drawn.
inline std::atomic<bool> g_test_join_eyes{true}; // Quad views: one draw for all four views, or one per eye.
inline constexpr uint32_t GAZE_LAYER_ABI = 4;
inline constexpr uint32_t GAZE_LAYER_READY = (1u << 0) | (1u << 3) | (1u << 5); // Active, session focused, gaze valid.
using GazeLayerFn = uint32_t(__cdecl*)(uint32_t version, void* output, uint32_t output_size);

// The point each eye looks at, as tangents from straight ahead of that eye (x right, y up). Per eye rather
// than averaged: with canted screens the two differ. Nothing unless both eyes are good and the sample is recent.
inline std::optional<std::array<Point, 2>> layer_tangents(const GazeLayerSnapshot& s, double age_ms) {
    if (s.abi != GAZE_LAYER_ABI || (s.status & GAZE_LAYER_READY) != GAZE_LAYER_READY || s.view_count < 2 || !(age_ms >= 0 && age_ms < 100)) { return std::nullopt; }
    std::array<Point, 2> out{};
    for (size_t eye = 0; eye < 2; ++eye) {
        const auto& v = s.views[eye];
        const float l = std::tan(v.fov_left), r = std::tan(v.fov_right), u = std::tan(v.fov_up), d = std::tan(v.fov_down);
        if (!(v.center_u >= 0 && v.center_u <= 1 && v.center_v >= 0 && v.center_v <= 1) || !(r > l) || !(u > d) || !std::isfinite(r - l) || !std::isfinite(u - d)) { return std::nullopt; }
        out[eye] = {l + v.center_u * (r - l), u - v.center_v * (u - d)};
    }
    return out;
}

// The gaze as tangents from straight ahead of an eye (x right, y up). Both rotations are in the head's space: with canted
// screens an eye's own "ahead" is not the head's.
template <typename Q> std::optional<Point> direction_tangents(const Q& gaze, const Q& eye) {
    const auto length = [](const Q& q) { return q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w; };
    if (!(std::abs(length(gaze) - 1) < 0.05f) || !(std::abs(length(eye) - 1) < 0.05f)) { return std::nullopt; }
    // The gaze seen from the eye: the eye's rotation undone. Its forward is -z.
    const Q e{-eye.x, -eye.y, -eye.z, eye.w};
    const Q q{e.w * gaze.x + e.x * gaze.w + e.y * gaze.z - e.z * gaze.y, e.w * gaze.y - e.x * gaze.z + e.y * gaze.w + e.z * gaze.x,
        e.w * gaze.z + e.x * gaze.y - e.y * gaze.x + e.z * gaze.w, e.w * gaze.w - e.x * gaze.x - e.y * gaze.y - e.z * gaze.z};
    const float x = -2 * (q.x * q.z + q.w * q.y), y = -2 * (q.y * q.z - q.w * q.x), z = 1 - 2 * (q.x * q.x + q.y * q.y);
    if (!(z > 0.1f)) { return std::nullopt; }
    return Point{x / z, y / z};
}

} // namespace uevr::quad_views
