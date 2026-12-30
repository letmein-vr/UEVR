#pragma once
// Says in the log what the game thread is doing when it works far too long in every frame, and with which objects.
// Looked at only then: a few hundred short looks over some seconds. While all is well it costs one look at the clock every two seconds.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <spdlog/spdlog.h>

namespace uevr::quad_views {
class BusyWatch {
public:
    // What was seen: the ways through the program, and the values each function held, by the number of looks.
    struct Seen {
        size_t looks{};
        std::vector<std::vector<uintptr_t>> ways{}; // Outermost function first.
        std::map<uintptr_t, size_t> held{};         // Value -> looks in which some function on the way held it.
    };
    static constexpr double TOO_LONG_MS = 9.0;

    static BusyWatch& get() { static BusyWatch* const one = new BusyWatch{}; return *one; } // Never taken down: its thread runs till the end.

    // On the game thread, once per frame. `name_objects` gets the values seen and answers which of them are objects, by name.
    template <typename NameObjects> void tick(NameObjects&& name_objects) {
        if (m_thread.load(std::memory_order_relaxed) == nullptr) {
            const auto self = open_self();
            if (self == nullptr) { return; }
            m_thread.store(self, std::memory_order_release);
            std::thread{[this] { watch(); }}.detach();
        }
        m_ticks.fetch_add(1, std::memory_order_relaxed);
        if (!m_ready.load(std::memory_order_acquire)) { return; }
        report(m_seen, name_objects(m_seen.held), m_work);
        m_seen = {};
        m_ready.store(false, std::memory_order_release);
    }

    static HANDLE open_self() {
        HANDLE self{};
        return DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0) ? self : nullptr;
    }

    // Looks at `thread` `looks` times. The thread is held only while its registers and stack are copied; the way is worked out afterwards from the copy.
    static Seen observe(HANDLE thread, size_t looks, DWORD every_ms) {
        Seen out{};
        std::vector<uint8_t> stack(STACK + 128);
        for (size_t i = 0; i < looks; ++i) {
            Sleep(every_ms);
            alignas(16) CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (SuspendThread(thread) == DWORD(-1)) { break; }
            // Nothing in here may take a lock or memory: the held thread could own it.
            const bool known = GetThreadContext(thread, &context) != FALSE;
            const auto from = uintptr_t(context.Rsp);
            auto* const copy = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(stack.data()) + 63) & ~uintptr_t(63)) + from % 64; // Aligned as the real one.
            SIZE_T got{};
            if (known) {
                while (got < STACK - 64) { // Page by page: the thread's stack may end soon.
                    const auto part = (std::min)(size_t(4096 - (from + got) % 4096), STACK - 64 - got);
                    SIZE_T now{};
                    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(from + got), copy + got, part, &now) || now != part) { break; }
                    got += part;
                }
            }
            ResumeThread(thread);
            if (!known || got < 64) { continue; }
            ++out.looks;
            walk(context, from, copy, got, out);
        }
        return out;
    }

    static std::string name_of(uintptr_t function) {
        HMODULE module{};
        wchar_t path[MAX_PATH]{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const wchar_t*>(function), &module)) { return "?"; }
        GetModuleFileNameW(module, path, MAX_PATH);
        std::string name{};
        const wchar_t* from = path;
        for (const auto* c = path; *c != 0; ++c) { if (*c == L'\\') { from = c + 1; } }
        for (; *from != 0 && *from != L'.' && name.size() < 8; ++from) { name += char(*from); }
        return std::format("{}+{:x}", name, function - reinterpret_cast<uintptr_t>(module));
    }

    // The way taken most: at every step the function most looks went on to, down to a tenth of all looks.
    static std::string main_way(const Seen& seen) {
        std::vector<const std::vector<uintptr_t>*> on{};
        for (const auto& way : seen.ways) { on.push_back(&way); }
        std::string out{};
        size_t told = seen.looks;
        for (size_t depth = 0;; ++depth) {
            std::map<uintptr_t, size_t> next{};
            for (const auto* way : on) { if (depth < way->size()) { ++next[(*way)[depth]]; } }
            const auto most = std::ranges::max_element(next, {}, [](const auto& e) { return e.second; });
            if (most == next.end() || most->second * 10 < seen.looks) { return out; }
            const auto function = most->first;
            out += out.empty() ? "" : " > ";
            out += name_of(function);
            if (most->second != told) { out += std::format(" {}%", most->second * 100 / seen.looks); told = most->second; }
            std::erase_if(on, [&](const auto* way) { return depth >= way->size() || (*way)[depth] != function; });
        }
    }

private:
    static constexpr size_t STACK = 64 * 1024, LOOKS = 300, MOST_REPORTS = 4;

    // The compiler may cut a function into parts; each part names the one it belongs to.
    static uintptr_t start_of(DWORD64 base, const RUNTIME_FUNCTION* entry) {
        for (int part = 0; part < 32; ++part) {
            const auto* const info = reinterpret_cast<const uint8_t*>(base + entry->UnwindData);
            if ((info[0] >> 3 & UNW_FLAG_CHAININFO) == 0) { break; }
            entry = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + ((info[2] + 1) & ~1) * 2);
        }
        return uintptr_t(base + entry->BeginAddress);
    }

    static void walk(CONTEXT context, uintptr_t from, uint8_t* copy, size_t size, Seen& out) {
        const auto to_copy = [&](DWORD64& value) { if (value >= from && value < from + size) { value = value - from + reinterpret_cast<uintptr_t>(copy); } };
        const auto end = reinterpret_cast<uintptr_t>(copy) + size;
        std::vector<uintptr_t> way{};
        std::set<uintptr_t> held{};
        DWORD64* const kept[]{&context.Rbx, &context.Rbp, &context.Rsi, &context.Rdi, &context.R12, &context.R13, &context.R14, &context.R15};
        to_copy(context.Rsp);
        for (size_t step = 0; step < 160 && context.Rip != 0; ++step) {
            for (auto* const reg : kept) {
                if (*reg > 0x10000 && *reg < 0x7FFFFFFFFFFF && *reg % 8 == 0 && (*reg < from || *reg >= from + size)) { held.insert(uintptr_t(*reg)); }
                to_copy(*reg);
            }
            DWORD64 base{};
            const auto entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
            if (context.Rsp < reinterpret_cast<uintptr_t>(copy) || context.Rsp + 8 > end) { break; }
            if (entry == nullptr) { // A function that keeps nothing: the way back lies on top.
                std::memcpy(&context.Rip, reinterpret_cast<const void*>(context.Rsp), 8);
                context.Rsp += 8;
                continue;
            }
            way.push_back(start_of(base, entry));
            if (!unwind(base, entry, context)) { break; }
        }
        std::ranges::reverse(way);
        out.ways.push_back(std::move(way));
        for (const auto value : held) { ++out.held[value]; }
    }

    // The copy may end in the middle of a function's part of the stack.
    static bool unwind(DWORD64 base, PRUNTIME_FUNCTION entry, CONTEXT& context) {
        __try {
            void* data{};
            DWORD64 frame{};
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &data, &frame, nullptr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    double worked() const {
        FILETIME made{}, ended{}, kernel{}, user{};
        GetThreadTimes(m_thread.load(), &made, &ended, &kernel, &user);
        const auto of = [](const FILETIME& t) { return double((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10000.0; };
        return of(kernel) + of(user);
    }

    void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR busy watch");
        int busy{};
        for (size_t reports = 0; reports < MOST_REPORTS;) {
            const auto work = worked();
            const auto ticks = m_ticks.load(std::memory_order_relaxed);
            Sleep(2000);
            const auto frames = m_ticks.load(std::memory_order_relaxed) - ticks;
            const auto each = frames != 0 ? (worked() - work) / double(frames) : 0.0;
            busy = frames >= 30 && each >= TOO_LONG_MS ? busy + 1 : 0; // Fewer frames: it is loading.
            if (busy < 2) { continue; }
            m_seen = observe(m_thread.load(), LOOKS, 7);
            m_work = each;
            m_ready.store(true, std::memory_order_release);
            ++reports;
            busy = 0;
            Sleep(20000);
            while (m_ready.load(std::memory_order_acquire)) { Sleep(500); }
        }
    }

    static void report(const Seen& seen, const std::vector<std::pair<size_t, std::string>>& objects, double work) {
        if (seen.looks == 0) { return; }
        SPDLOG_WARN("[Busy] The game thread works {:.1f} ms in every frame. Way taken most, of {} looks: {}", work, seen.looks, main_way(seen));
        std::map<uintptr_t, size_t> through{}, innermost{};
        for (const auto& way : seen.ways) {
            for (const auto f : std::set<uintptr_t>(way.begin(), way.end())) { ++through[f]; }
            if (!way.empty()) { ++innermost[way.back()]; }
        }
        const auto list = [&](const std::map<uintptr_t, size_t>& of, size_t most) {
            std::vector<std::pair<size_t, uintptr_t>> order{};
            for (const auto& [f, n] : of) { order.emplace_back(n, f); }
            std::ranges::sort(order, std::greater{});
            std::string out{};
            for (size_t i = 0; i < order.size() && i < most; ++i) { out += std::format(" {} {}%", name_of(order[i].second), order[i].first * 100 / seen.looks); }
            return out;
        };
        SPDLOG_WARN("[Busy] In:{} | through:{}", list(innermost, 12), list(through, 60));
        for (const auto& [looks, name] : objects) { SPDLOG_WARN("[Busy] {}% with {}", looks * 100 / seen.looks, name); }
    }

    std::atomic<HANDLE> m_thread{};
    std::atomic<uint64_t> m_ticks{};
    std::atomic<bool> m_ready{};
    Seen m_seen{};
    double m_work{};
};
} // namespace uevr::quad_views
