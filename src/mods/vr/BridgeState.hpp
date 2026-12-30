#pragma once
// What OFXR-Bridge is doing right now, asked of itself (its provider_api.hpp). Only DLSS-G gains from two pictures and our movement: its
// optical flow looked and ran worse with them (user, 2026-12-29), and with generation off they are only more work.
#include <windows.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace uevr::quad_views {
class BridgeState {
public:
    static BridgeState& get() { static auto* const one = new BridgeState{}; return *one; }

    enum State : int { ABSENT, OFF, OTHER, DLSSG }; // OFF: there, but its frame generation is switched off. OTHER: optical flow, Hybrid and the like.
    State state() {
        const auto now = nanoseconds();
        auto due = m_due.load(std::memory_order_relaxed);
        if (now < due || !m_due.compare_exchange_strong(due, now + 50'000'000)) { return (State)m_state.load(std::memory_order_relaxed); }
        const auto bridge = GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll");
        const auto ask = bridge != nullptr ? (int (*)(Snapshot*))GetProcAddress(bridge, "OFXR_GetControlSnapshotV2") : nullptr;
        Snapshot s{};
        const int found = bridge == nullptr ? ABSENT : ask == nullptr || ask(&s) == 0 ? OTHER : s.enabled == 0 ? OFF : s.frame_generation == 2 ? DLSSG : OTHER;
        if (m_state.exchange(found) != found) { spdlog::info("[Bridge] Frame generation {}", found == ABSENT ? "not there" : found == OFF ? "off: whole eyes" : found == DLSSG ? "DLSS-G: two pictures" : "of another kind: whole eyes"); }
        return (State)found;
    }

private:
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
    std::atomic<int> m_state{ABSENT};
};
} // namespace uevr::quad_views
