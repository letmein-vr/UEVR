#pragma once
// What OFXR-Bridge is doing right now, asked of itself (its provider_api.hpp). Only DLSS-G gains from two pictures and our movement: its
// optical flow looked and ran worse with them (user, 2026-12-29), and with generation off they are only more work.
#include <windows.h>
#include <spdlog/spdlog.h>

#include "AutoStraight.hpp"
#include "HeadsetPath.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace uevr::quad_views {
class BridgeState {
public:
    static BridgeState& get() { static auto* const one = new BridgeState{}; return *one; }

    enum State : int { ABSENT, OFF, OTHER, DLSSG }; // OFF: there, but generates nothing: switched off, or its Auto has no need to (then our 1x). OTHER: optical flow, Hybrid and the like.
    State state() {
        const auto now = nanoseconds();
        auto due = m_due.load(std::memory_order_relaxed);
        if (now < due || !m_due.compare_exchange_strong(due, now + 50'000'000)) { return (State)m_state.load(std::memory_order_relaxed); }
        const auto bridge = GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll");
        const auto ask = bridge != nullptr ? (int (*)(Snapshot*))GetProcAddress(bridge, "OFXR_GetControlSnapshotV2") : nullptr;
        Snapshot s{};
        int found = bridge == nullptr ? ABSENT : ask == nullptr || ask(&s) == 0 ? OTHER : s.enabled == 0 ? OFF : s.frame_generation == 2 ? DLSSG : OTHER;
        const bool on = found == DLSSG || found == OTHER;
        const bool by_itself = on && auto_with_1x(now, s.frame_generation) && headset_path::path().possible();
        if (m_auto.exchange(by_itself) != by_itself) { m_anew = true; spdlog::info("[Bridge] Auto with 1x {}", by_itself ? "on: the game's own frames go straight to SteamVR, generated ones only when it can not hold the rate" : "off"); }
        if (by_itself && (m_anew || m_rate.straight())) { found = OFF; }
        if (m_state.exchange(found) != found && !by_itself) { spdlog::info("[Bridge] Frame generation {}", found == ABSENT ? "not there" : found == OFF ? "off: whole eyes" : found == DLSSG ? "DLSS-G: two pictures" : "of another kind: whole eyes"); }
        return (State)found;
    }

    // On the thread that waits for the frames.
    void waited(double waited_ms, double period_ms) {
        if (!m_auto) { return; }
        if (m_anew.exchange(false)) { m_rate.begin_anew(); }
        if (!m_rate.frame(double(nanoseconds()) / 1e9, waited_ms, period_ms)) { return; }
        m_due = 0;
        if (m_rate.straight()) { spdlog::info("[Bridge] Auto: 1x, straight to SteamVR (nine of ten frames need at most {:.1f} of {:.1f} ms)", m_rate.needed_ms(), period_ms); }
        else { spdlog::info("[Bridge] Auto: generated frames, the game kept only {:.0f}% of the headset's steps", m_rate.kept() * 100.0); }
    }

private:
    // Set in the bridge's menu, but told by none of its functions: read from its file for this game, once a second and only if it changed.
    bool auto_with_1x(int64_t now, int kind) {
        if (now >= m_file_due) {
            m_file_due = now + 1'000'000'000;
            static const std::wstring file = [] {
                wchar_t folder[MAX_PATH]{}, program[MAX_PATH]{};
                if (GetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR", folder, MAX_PATH) == 0) { GetEnvironmentVariableW(L"LOCALAPPDATA", folder, MAX_PATH); wcscat_s(folder, L"\\ofxr-bridge"); }
                GetModuleFileNameW(nullptr, program, MAX_PATH);
                const auto* const name = wcsrchr(program, L'\\');
                return std::wstring{folder} + L"\\Profiles" + (name != nullptr ? name : L"\\") + L".ini";
            }();
            WIN32_FILE_ATTRIBUTE_DATA about{};
            if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &about) && CompareFileTime(&about.ftLastWriteTime, &m_file_time) != 0) {
                m_file_time = about.ftLastWriteTime;
                const auto read = [&](const wchar_t* key) { return GetPrivateProfileIntW(L"ofxr", key, 0, file.c_str()) != 0; };
                m_file_auto = read(L"auto_multiplier");
                m_file_1x = read(L"auto_allow_1x");
            }
        }
        return m_file_auto && (m_file_1x || kind == 1) && kind != 4; // As the bridge takes it: optical flow always allows 1x, kind 4 has no Auto.
    }

    struct Snapshot { // OFXR_ControlSnapshotV2
        uint32_t struct_size{sizeof(Snapshot)}, api_version{2};
        uint32_t settings_size{32};
        int32_t enabled{}, backend{}, preset{}, scale{}, backward{}, motion_vectors{}, frame_generation{};
        uint64_t revision{};
        uint32_t sessions{}, pending{}, bypass{}, ready{}, errors{};
        int32_t last_error{};
        uint32_t providers{};
    };
    static_assert(offsetof(Snapshot, enabled) == 12 && offsetof(Snapshot, revision) == 40 && sizeof(Snapshot) == 80);
    static int64_t nanoseconds() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    std::atomic<int64_t> m_due{};
    int64_t m_file_due{}; // These four: only whoever moved m_due on.
    FILETIME m_file_time{};
    bool m_file_auto{}, m_file_1x{};
    std::atomic<bool> m_auto{}, m_anew{};
    AutoStraight m_rate{};
    std::atomic<int> m_state{ABSENT};
};
} // namespace uevr::quad_views
