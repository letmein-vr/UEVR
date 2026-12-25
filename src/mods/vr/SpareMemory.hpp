#pragma once
// After every clean-up of unused objects the engine hands all its spare memory back to Windows: it empties the reserves of every thread,
// waits for each of them to do so, and frees the pages the drawing threads are about to ask for again. On the way through the world that
// is 5 to 7 ms in one frame, once 21, and nearly all of what such a clean-up takes. As long as the PC has memory to spare it is left out:
// the reserves are used again instead, and grow no further than the game has needed at once.
#include <atomic>

#include <safetyhook.hpp>
#include <spdlog/spdlog.h>

#include "SpareMemoryRule.hpp"

namespace uevr::quad_views {
class SpareMemory {
public:
    static void install(std::span<uint8_t> code) {
        if (const auto at = SpareMemoryRule::find(code)) { s_hook = safetyhook::create_inline(reinterpret_cast<void*>(code.data() + *at), &trim); }
        SPDLOG_INFO("[SpareMemory] {}", s_hook ? "Kept while there is plenty" : "Not found: given back as the game does it");
    }

    static inline std::atomic<bool> g_keep{true}; // For tests: off is as without us.

    static void report() {
        LARGE_INTEGER second{};
        QueryPerformanceFrequency(&second);
        const auto given = s_given.exchange(0), kept = s_kept.exchange(0);
        SPDLOG_INFO("[SpareMemory] {} given back, {:.2f} ms each; {} times kept", given, 1000.0 * double(s_ticks.exchange(0)) / double(second.QuadPart) / double((std::max)(given, uint64_t{1})), kept);
    }

private:
    static void trim(bool threads_too) {
        MEMORYSTATUSEX memory{sizeof(memory)};
        if (g_keep.load(std::memory_order_relaxed) && GlobalMemoryStatusEx(&memory) && SpareMemoryRule::plenty(memory.ullAvailPhys, memory.ullAvailPageFile)) { ++s_kept; return; }
        LARGE_INTEGER before{}, after{};
        QueryPerformanceCounter(&before);
        s_hook.call<void>(threads_too);
        QueryPerformanceCounter(&after);
        s_ticks += after.QuadPart - before.QuadPart;
        ++s_given;
    }

    static inline safetyhook::InlineHook s_hook{};
    static inline std::atomic<uint64_t> s_given{}, s_kept{};
    static inline std::atomic<int64_t> s_ticks{};
};
} // namespace uevr::quad_views
