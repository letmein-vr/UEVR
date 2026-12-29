#pragma once
// Tells OFXR-Bridge which camera each DLSS call belongs to. With quad views DLSS makes four pictures, none as large as an eye. The bridge
// can lay them over the eyes by their cameras, which it reads from NVIDIA's Streamline: slSetConstants, then slEvaluateFeature around the
// DLSS call. The game never makes those calls for its views. We do, and answer them ourselves: Streamline never sees them.
// Our hooks must be there before the bridge's, which then lie on top of ours: install() goes before xrCreateInstance.
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <windows.h>
#include <safetyhook.hpp>
#include <spdlog/spdlog.h>
#include "../../utility/Logging.hpp"
#include "QuadViewGaze.hpp"
#include "CallOriginal.hpp"
#include "QuadViews.hpp"

namespace uevr::quad_views::bridge_camera {
struct Guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
struct Head { const void* next{}; Guid type{}; size_t version{}; };
struct Token { explicit Token(uint32_t n) : m_number{n} {} virtual uint32_t number() const { return m_number; } private: uint32_t m_number; };
struct Viewport { Head head{nullptr, {0x171b6435, 0x9b3c, 0x4fc8, {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4}}, 1}; uint32_t value{}; };
struct Constants { // Streamline 2, version 2.
    Head head{nullptr, {0xdcd35ad7, 0x4e4a, 0x4bad, {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe}}, 2};
    float to_clip[16]{}, to_view[16]{}, to_lens[16]{}, to_previous[16]{}, from_previous[16]{};
    float jitter[2]{}, scale[2]{1, 1}, pinhole[2]{};
    float position[3]{}, up[3]{}, right[3]{}, forward[3]{};
    float near_z{}, far_z{}, fov{}, aspect{}, invalid{std::numeric_limits<float>::max()};
    char inverted{1}, camera_included{1}, three_d{0}, reset{0}, flat{0}, dilated{0}, jittered{0};
    float separation{40.0f};
};
static_assert(sizeof(Head) == 32 && offsetof(Constants, jitter) == 352 && offsetof(Constants, near_z) == 424 && offsetof(Constants, inverted) == 444 && offsetof(Viewport, value) == 32);

struct Call { const void* token{}; uint32_t (*run)(void*){}; void* data{}; uint32_t result{}; bool ran{}; };
inline thread_local Call* t_call{};
inline safetyhook::InlineHook g_constants{}, g_evaluate{};
inline void *g_set{}, *g_run{};
inline std::atomic<uint32_t> g_told{};

inline int on_constants(const void* values, const void* token, const void* viewport) {
    if (t_call != nullptr && t_call->token == token) { return 0; }
    return call_original<int>(g_constants, values, token, viewport);
}
inline int on_evaluate(uint32_t feature, const void* token, const void** inputs, uint32_t count, void* list) {
    if (auto* const call = t_call; call != nullptr && call->token == token) {
        if (!call->ran) { call->ran = true; call->result = call->run(call->data); }
        return 0;
    }
    return call_original<int>(g_evaluate, feature, token, inputs, count, list);
}
inline bool bridge_enabled() {
    // The test game loads the bridge for itself alone, so the registry does not name it.
    char layers[512]{}, test[8]{};
    if (GetEnvironmentVariableA("UEVR_TEST_DIR", test, sizeof(test)) != 0 && GetEnvironmentVariableA("XR_ENABLE_API_LAYERS", layers, sizeof(layers)) != 0
        && std::string_view{layers}.find("OFXRBridge") != std::string_view::npos) { return true; }
    for (const auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY key{};
        if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &key) != ERROR_SUCCESS) { continue; }
        bool found{};
        for (DWORD i = 0; !found; ++i) {
            wchar_t name[1024]{}; DWORD length = 1024, value{1}, size = sizeof(value);
            const auto result = RegEnumValueW(key, i, name, &length, nullptr, nullptr, (BYTE*)&value, &size);
            if (result == ERROR_NO_MORE_ITEMS || (result != ERROR_SUCCESS && result != ERROR_MORE_DATA)) { break; }
            found = result == ERROR_SUCCESS && value == 0 && std::wstring_view{name}.find(L"OFXRBridge") != std::wstring_view::npos;
        }
        RegCloseKey(key);
        if (found) { return true; }
    }
    return false;
}
inline bool ready() { return g_constants && g_evaluate; }
inline void install() {
    if (ready() || !bridge_enabled()) { return; }
    const auto streamline = GetModuleHandleW(L"sl.interposer.dll");
    if (streamline == nullptr || GetProcAddress(streamline, "slGetNewFrameToken") == nullptr) { SPDLOG_INFO("[BridgeCamera] OFXR-Bridge is on, but the game has no Streamline 2 loaded"); return; }
    g_set = (void*)GetProcAddress(streamline, "slSetConstants"); g_run = (void*)GetProcAddress(streamline, "slEvaluateFeature");
    if (g_set == nullptr || g_run == nullptr) { return; }
    g_constants = safetyhook::create_inline(g_set, (void*)&on_constants);
    g_evaluate = safetyhook::create_inline(g_run, (void*)&on_evaluate);
    if (ready()) {
        // DLSS-G resets the card after a few pictures with quad views, with the compute queue's work left undone (cause not proven).
        // So with the bridge that queue gets only what the game itself gives it, and each view runs its own materials.
        g_test_side_reflections.store(false);
        g_test_merge_materials.store(false);
        // Experiment: nothing the views share stays on. Without a reset one of these is at fault, with one none of them is.
        for (auto* const shared : {&g_test_share_light, &g_test_merge_culling, &g_test_share_fog_light, &g_test_share_casters, &g_test_share_sun, &g_test_seen_materials,
                 &g_test_inner_skip, &g_test_join_eyes, &g_test_one_depth_list, &g_test_spread_sky, &g_test_hair_once, &g_test_lens_mask}) { shared->store(false); }
        SPDLOG_INFO("[BridgeCamera] Experiment: everything the views share is off");
    }
    SPDLOG_INFO("[BridgeCamera] OFXR-Bridge is on: the cameras of the four views {}", ready() ? "will be passed on" : "cannot be passed on");
}

inline bool fill(Constants& out, const WarpView& view) {
    const auto& m = view.lens;
    const double a = m[0][0], b = m[1][1], x = m[2][0], y = m[2][1], near_z = m[3][2];
    if (!(a > 0) || !(b > 0) || !(near_z > 0) || std::abs(m[2][3] - 1) > 1e-4) { return false; }
    for (int r = 0; r < 4; ++r) { for (int c = 0; c < 4; ++c) { out.to_clip[r * 4 + c] = float(m[r][c]); } out.to_lens[r * 5] = 1; }
    out.to_view[0] = float(1 / a); out.to_view[5] = float(1 / b); out.to_view[11] = float(1 / near_z);
    out.to_view[12] = float(-x / a); out.to_view[13] = float(-y / b); out.to_view[14] = 1;
    for (int i = 0; i < 16; ++i) { out.to_previous[i] = out.from_previous[i] = std::numeric_limits<float>::quiet_NaN(); } // Not known here: the movement holds it all.
    const auto axes = axes_of(view.pose.rotation);
    for (int i = 0; i < 3; ++i) { out.position[i] = float(view.pose.location[i]); out.forward[i] = float(axes[0][i]); out.right[i] = float(axes[1][i]); out.up[i] = float(axes[2][i]); }
    out.near_z = float(near_z); out.far_z = float(near_z * 10000); /* None in truth, but the bridge refuses that; its own value for UEVR. */ out.fov = float(2 * std::atan(1 / b)); out.aspect = float(b / a);
    return true;
}
// Runs `run` once, with the camera of `view` told to the bridge around it.
inline uint32_t with_camera(const WarpView& view, uint32_t index, uint32_t frame, void* list, uint32_t (*run)(void*), void* data) {
    Constants values{};
    if (!ready() || t_call != nullptr) { return run(data); }
    if (!fill(values, view)) { SPDLOG_INFO_EVERY_N_SEC(5, "[BridgeCamera] View {} of frame {} has no usable lens", index, frame); return run(data); }
    const Token token{frame};
    Viewport viewport{}; viewport.value = 0x51560000u + index;
    Call call{&token, run, data};
    t_call = &call;
    reinterpret_cast<int (*)(const void*, const void*, const void*)>(g_set)(&values, &token, &viewport);
    const void* inputs[]{&viewport};
    reinterpret_cast<int (*)(uint32_t, const void*, const void**, uint32_t, void*)>(g_run)(0, &token, inputs, 1, list);
    t_call = nullptr;
    if (!call.ran) { return run(data); }
    if (g_told.fetch_add(1) == 0) { SPDLOG_INFO("[BridgeCamera] First camera passed on"); }
    return call.result;
}
} // namespace uevr::quad_views::bridge_camera
