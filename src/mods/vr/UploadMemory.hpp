#pragma once
// The memory through which new geometry and textures reach the graphics card is given back 20 frames after it was last used, and
// made again at the next burst while the thread that draws waits. Walking through a town on 2026-12-25: 13 times in 20 seconds,
// 5 to 7 ms each, nearly all of them for Nanite's page upload. Here the empty blocks stay for the next burst: none of those left,
// for about 115 MB of ordinary memory. The same fault and cure as "UploadMemoryKeep" of the Oblivion Remastered Performance Fix
// (LTSharpe, MIT licence).
#include <algorithm>
#include <atomic>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <spdlog/spdlog.h>

#include "UploadMemoryCode.hpp"

namespace uevr::quad_views {
class UploadMemory : public UploadMemoryCode {
public:
    static void install(std::span<uint8_t> code) {
        const auto at = find(code);
        if (!at) { SPDLOG_WARN("[UploadMemory] The clean-up was not found: left as the game does it"); return; }
        s_frames = code.data() + *at;
        static std::atomic_flag started{};
        if (!started.test_and_set()) { std::thread{&watch}.detach(); }
    }

    static inline std::atomic<bool> g_keep{true}; // For tests: off is as without us.

private:
    static inline uint8_t* s_frames{};

    static void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR upload memory");
        uint32_t now{GAME_FRAMES};
        for (;; Sleep(1000)) {
            MEMORYSTATUSEX memory{.dwLength = sizeof(memory)};
            if (!GlobalMemoryStatusEx(&memory)) { continue; }
            const auto wanted = g_keep.load(std::memory_order_relaxed) ? frames_for((std::min)(memory.ullAvailPhys, memory.ullAvailPageFile), now) : GAME_FRAMES;
            if (wanted == now) { continue; }
            DWORD protection{};
            if (!VirtualProtect(s_frames, sizeof(wanted), PAGE_EXECUTE_READWRITE, &protection)) { continue; }
            if (reinterpret_cast<uintptr_t>(s_frames) % 64 <= 60) { // In one piece: the game may be reading it.
                *reinterpret_cast<volatile uint32_t*>(s_frames) = wanted;
            } else {
                InterlockedExchange(reinterpret_cast<volatile LONG*>(s_frames), LONG(wanted));
            }
            VirtualProtect(s_frames, sizeof(wanted), protection, &protection);
            FlushInstructionCache(GetCurrentProcess(), s_frames, sizeof(wanted));
            now = wanted;
            SPDLOG_INFO("[UploadMemory] Empty upload blocks are {}; {} MB of memory free", now == KEEP_FRAMES ? "kept" : "given back after 20 frames", (std::min)(memory.ullAvailPhys, memory.ullAvailPageFile) >> 20);
        }
    }
};
} // namespace uevr::quad_views
