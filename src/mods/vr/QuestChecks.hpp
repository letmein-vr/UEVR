#pragma once
// The game goes through its quest checks ("is the player near this place yet?") a slice at a time when time is short, and carries on
// where it stopped in the next frame. On a fast processor time is never short: in a town all 550 are done 90 times a second. Here
// they get the time for 30 rounds a second, at any frame rate. Each check is told the time now, not a step, so nothing runs slower.
// (Its own setting for this does not hold: the queues lend each other what they do not use.)
#include <atomic>

#include <safetyhook.hpp>
#include <spdlog/spdlog.h>

#include "QuestChecksPace.hpp"

namespace uevr::quad_views {
class QuestChecks {
public:
    static void install(std::span<uint8_t> code) {
        if (const auto at = QuestChecksPace::find(code)) { s_hook = safetyhook::create_inline(reinterpret_cast<void*>(code.data() + *at), &run); }
        SPDLOG_INFO("[QuestChecks] {}", s_hook ? "Spread over frames" : "Not found: left as the game does it");
    }

    static inline std::atomic<bool> g_spread{true}; // For tests: off is as without us.
    static inline std::atomic<bool> g_report{};

private:
    struct Time { int64_t start{}, limit{}; };

    static int64_t run(uint8_t* list, float now, Time* time, uint16_t* count) { // On the game's main thread only.
        // There is a second list, empty in the town, that is gone through right after the first: leave it out of the reckoning.
        if (*reinterpret_cast<const int32_t*>(list + 0x50) <= 0 || (s_list != nullptr && s_list != list && ++s_others < 300)) { return s_hook.call<int64_t>(list, now, time, count); }
        if (s_list != list) { s_list = list; s_pace = {}; s_last = 0; }
        s_others = 0;
        LARGE_INTEGER before{}, after{}, second{};
        QueryPerformanceCounter(&before);
        QueryPerformanceFrequency(&second);
        const auto items = *reinterpret_cast<const int32_t*>(list + 0x50);
        const auto counted = *count;
        auto ours = *time;
        const bool spread = g_spread.load(std::memory_order_relaxed);
        if (spread) { ours.limit = s_pace.slice(time->limit); }
        const auto result = s_hook.call<int64_t>(list, now, spread ? &ours : time, count);
        QueryPerformanceCounter(&after);
        const auto since = s_last == 0 ? 0.0 : double(before.QuadPart - s_last) / double(second.QuadPart);
        s_last = before.QuadPart;
        const auto done = uint16_t(*count - counted);
        const auto ticks = after.QuadPart - before.QuadPart;
        if (spread) { s_pace.done(items, done, ticks, since); }
        s_frames++; s_done += done; s_ticks += ticks;
        if (g_report.exchange(false)) {
            SPDLOG_INFO("[QuestChecks] {}: {} checks, {:.0f} a frame, {:.3f} ms a frame; {} rounds, the longest {:.0f} ms", spread ? "spread" : "as the game does it", items,
                double(s_done) / double(s_frames), 1000.0 * double(s_ticks) / double(s_frames) / double(second.QuadPart), s_pace.rounds(), 1000.0 * s_pace.longest_round_s());
            s_frames = 0; s_done = 0; s_ticks = 0; s_pace.forget_rounds();
        }
        return result;
    }

    static inline safetyhook::InlineHook s_hook{};
    static inline QuestChecksPace s_pace{};
    static inline uint8_t* s_list{}; // The one we pace; another takes its place when this one is no longer used.
    static inline uint32_t s_others{};
    static inline int64_t s_last{}, s_ticks{};
    static inline uint64_t s_frames{}, s_done{};
};
} // namespace uevr::quad_views
