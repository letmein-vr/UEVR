#pragma once
// What OFXR-Bridge is doing right now, asked of itself (its provider_api.hpp), and the pace it no longer keeps with frame generation off:
// once one picture comes late it lets the game run ahead for half a second and throws overtaken pictures away. In the headset 37 of the
// game's 82 pictures a second were left (2026-12-29). So the game is held to one frame per step of the headset, as SteamVR itself would.
#include <windows.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

#include "Appointments.hpp"

namespace uevr::quad_views {
class BridgeState {
public:
    static BridgeState& get() { static auto* const one = new BridgeState{}; return *one; }

    enum State : int { ABSENT, OFF, GENERATING }; // OFF: there, but its frame generation is switched off.
    State state() {
        const auto now = nanoseconds();
        auto due = m_due.load(std::memory_order_relaxed);
        if (now < due || !m_due.compare_exchange_strong(due, now + 50'000'000)) { return (State)m_state.load(std::memory_order_relaxed); }
        const auto bridge = GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll");
        const auto ask = bridge != nullptr ? (int (*)(Snapshot*))GetProcAddress(bridge, "OFXR_GetControlSnapshotV2") : nullptr;
        Snapshot s{};
        // One that does not answer is taken to generate: so it was before we asked.
        const int found = bridge == nullptr ? ABSENT : ask == nullptr || ask(&s) == 0 || s.enabled != 0 ? GENERATING : OFF;
        if (m_state.exchange(found) != found) { spdlog::info("[Bridge] Frame generation {}", found == ABSENT ? "not there" : found == OFF ? "off: whole eyes, one frame per step of the headset" : "on"); }
        return (State)found;
    }

    // Right before xrWaitFrame, on its thread. step: the headset's, from the last answer.
    void pace(int64_t step) {
        if (state() != OFF || step < 4'000'000 || step > 50'000'000) { m_appointments.forget(); return; }
        const auto now = nanoseconds(), at = m_appointments.next(now, step);
        ++m_frames;
        if (at > now) {
            static thread_local const HANDLE s_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            LARGE_INTEGER due{};
            due.QuadPart = -(at - now) / 100;
            if (s_timer != nullptr && SetWaitableTimer(s_timer, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(s_timer, 60); }
            ++m_held; m_held_ns += at - now;
        }
        if (now < m_tell) { return; }
        if (m_tell != 0) { spdlog::info("[Bridge] Generation off: {} frames, {} of them held back, {:.1f} ms each", m_frames, m_held, m_held ? m_held_ns / 1e6 / m_held : 0.0); }
        m_tell = now + 10'000'000'000; m_frames = m_held = 0; m_held_ns = 0;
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
    Appointments m_appointments{}; // From here on only xrWaitFrame's thread.
    uint32_t m_frames{}, m_held{};
    int64_t m_held_ns{}, m_tell{};
};
} // namespace uevr::quad_views
