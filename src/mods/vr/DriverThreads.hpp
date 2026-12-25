#pragma once
// The graphics driver makes shaders faster in the background, on four threads at once, each time things come into view for the
// first time. On 2026-12-24 that took 3.5 processor cores for seconds on the way to the stairs of the first house: with the game's
// own five more than the eight there are. The threads already have the lowest priority, but share their cores' insides with the
// game's. Here they are kept on one logical processor: the same work gets done, only over a longer time.
#include <atomic>
#include <cwchar>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <spdlog/spdlog.h>

namespace uevr::quad_views {
class DriverThreads {
public:
    static inline std::atomic<int> g_most{1}; // Logical processors they may use; 0: all, as without us.

    // Once per frame, any thread.
    static void run() {
        static std::atomic_flag started{};
        if (!started.test_and_set()) { std::thread{&watch}.detach(); }
    }

private:
    static void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR driver threads");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        using Next = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
        const auto next = reinterpret_cast<Next>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread"));
        if (next == nullptr) { return; }
        int told{-1};
        for (;; Sleep(1000)) {
            DWORD_PTR all{}, system{};
            if (!GetProcessAffinityMask(GetCurrentProcess(), &all, &system) || all == 0) { continue; }
            const int most = g_most.load(std::memory_order_relaxed);
            DWORD_PTR wanted{};
            for (int bit = 63, left = most; bit >= 0 && left > 0; --bit) { // The last ones: Windows itself favours the first.
                if ((all >> bit) & 1) { wanted |= DWORD_PTR{1} << bit; --left; }
            }
            if (wanted == 0) { wanted = all; }
            int found{};
            HANDLE thread{};
            for (;;) {
                HANDLE following{};
                const bool more = next(GetCurrentProcess(), thread, THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, 0, 0, &following) >= 0;
                if (thread != nullptr) { CloseHandle(thread); }
                if (!more) { break; }
                thread = following;
                PWSTR name{};
                if (SUCCEEDED(GetThreadDescription(thread, &name)) && name != nullptr) {
                    // Only where it is the lowest priority: anything else may be waited for.
                    if (std::wcsncmp(name, L"D3D Background Thread", 21) == 0 && GetThreadPriority(thread) == THREAD_PRIORITY_IDLE && SetThreadAffinityMask(thread, wanted) != 0) { ++found; }
                    LocalFree(name);
                }
            }
            if (found != 0 && found * 100 + most != told) {
                told = found * 100 + most;
                SPDLOG_INFO("[DriverThreads] {} threads of the graphics driver may use {} logical processors", found, most > 0 ? std::to_string(most) : "all");
            }
        }
    }
};
} // namespace uevr::quad_views
