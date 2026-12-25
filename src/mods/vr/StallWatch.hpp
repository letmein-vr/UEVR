#pragma once
// Says in the log why the game stood still. When the game thread has not come round for 45 ms, another thread looks a few times
// where it is, and once it goes on writes down how long that took and which functions were seen most.
// Nothing is touched while the game runs smoothly: a tick is one store.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <spdlog/spdlog.h>

namespace uevr::quad_views {
class StallWatch {
public:
    static StallWatch& get() { static StallWatch* const one = new StallWatch{}; return *one; } // Never taken down: its thread runs till the end.

    // On the game thread, once per frame.
    void tick() {
        if (m_handle.load(std::memory_order_relaxed) == nullptr) {
            HANDLE self{};
            if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) { return; }
            m_id = GetCurrentThreadId();
            m_handle.store(self, std::memory_order_release);
            std::thread{[this] { watch(); }}.detach();
        }
        if (GetCurrentThreadId() == m_id) { m_last.store(now(), std::memory_order_release); }
    }

private:
    static constexpr int64_t STANDS_MS = 45, GIVEN_UP_MS = 20000, EVERY_MS = 2000;
    static constexpr size_t LOOKS = 40, STACK = 24 * 1024;
    struct Look { uintptr_t at{}; size_t size{}; std::array<uintptr_t, STACK / sizeof(uintptr_t)> stack{}; };

    static int64_t now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    double worked() const {
        FILETIME made{}, ended{}, kernel{}, user{};
        GetThreadTimes(m_handle.load(), &made, &ended, &kernel, &user);
        const auto of = [](const FILETIME& t) { return double((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10000.0; };
        return of(kernel) + of(user);
    }

    // The thread is held for some microseconds. Nothing in between may take a lock or memory: the held thread could own it.
    bool look(Look& out) const {
        const auto thread = m_handle.load();
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        if (SuspendThread(thread) == DWORD(-1)) { return false; }
        const bool known = GetThreadContext(thread, &context) != FALSE;
        SIZE_T got{};
        if (known) {
            for (size_t want = STACK; want >= 1024 && got == 0; want /= 2) {
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(context.Rsp), out.stack.data(), want, &got)) { got = 0; }
            }
        }
        ResumeThread(thread);
        out.at = known ? context.Rip : 0;
        out.size = got / sizeof(uintptr_t);
        return known;
    }

    static std::string name_of(uintptr_t function) {
        HMODULE module{};
        wchar_t path[MAX_PATH]{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const wchar_t*>(function), &module)) { return {}; }
        GetModuleFileNameW(module, path, MAX_PATH);
        std::string name{};
        const wchar_t* from = path;
        for (const auto* c = path; *c != 0; ++c) { if (*c == L'\\') { from = c + 1; } }
        for (; *from != 0 && *from != L'.' && name.size() < 12; ++from) { name += char(*from); }
        return std::format("{}+{:x}", name, function - reinterpret_cast<uintptr_t>(module));
    }
    static uintptr_t function_at(uintptr_t address) {
        DWORD64 base{};
        const auto* const entry = RtlLookupFunctionEntry(address, &base, nullptr);
        return entry != nullptr ? uintptr_t(base + entry->BeginAddress) : 0;
    }
    // Whether the code before `address` is a call: what else lies on a stack is seldom a way back.
    static bool after_call(uintptr_t address) {
        std::array<uint8_t, 7> code{};
        SIZE_T got{};
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address - code.size()), code.data(), code.size(), &got) || got != code.size()) { return false; }
        return code[2] == 0xE8 || code[5] == 0xFF || code[4] == 0xFF || code[1] == 0xFF || code[0] == 0xFF;
    }

    void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR stall watch");
        std::vector<Look> looks(LOOKS);
        int64_t told{};
        for (;;) {
            Sleep(10);
            const auto last = m_last.load(std::memory_order_acquire);
            if (now() - last < STANDS_MS) { continue; }
            const auto before = worked();
            size_t count{};
            while (m_last.load(std::memory_order_acquire) == last) {
                if (now() - last > GIVEN_UP_MS) { break; }
                if (count < LOOKS && look(looks[count])) { ++count; }
                Sleep(count < 12 ? 5 : 60); // Close together at first, then spread over a long stay.
            }
            const auto took = m_last.load(std::memory_order_acquire) - last;
            const auto work = worked() - before;
            if (took <= 0 || now() - told < EVERY_MS) { continue; }
            told = now();
            std::map<uintptr_t, size_t> innermost{}, seen{};
            for (size_t i = 0; i < count; ++i) {
                if (const auto f = function_at(looks[i].at)) { ++innermost[f]; }
                std::vector<uintptr_t> once{};
                for (size_t k = 0; k < looks[i].size; ++k) {
                    const auto value = looks[i].stack[k];
                    if (value < 0x10000 || value > 0x7FFFFFFFFFFF) { continue; }
                    const auto f = function_at(value);
                    if (f != 0 && std::ranges::find(once, f) == once.end() && after_call(value)) { once.push_back(f); }
                }
                for (const auto f : once) { ++seen[f]; }
            }
            const auto list = [count](const std::map<uintptr_t, size_t>& from, size_t most) {
                std::vector<std::pair<size_t, uintptr_t>> order{};
                for (const auto& [f, n] : from) { order.emplace_back(n, f); }
                std::ranges::sort(order, std::greater{});
                std::string out{};
                for (size_t i = 0; i < order.size() && i < most; ++i) { out += std::format(" {} {}%", name_of(order[i].second), order[i].first * 100 / (std::max)(count, size_t(1))); }
                return out;
            };
            SPDLOG_WARN("[Stall] The game thread stood for {} ms, working {:.0f} ms of the time after the first {}. In:{} | through:{}", took, work, STANDS_MS, list(innermost, 6), list(seen, 28));
        }
    }

    std::atomic<HANDLE> m_handle{};
    DWORD m_id{};
    std::atomic<int64_t> m_last{};
};
} // namespace uevr::quad_views
