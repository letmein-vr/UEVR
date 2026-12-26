#pragma once
// Why a single frame took long. Only for measuring: runs when record_frames.txt lies in the game's profile.
// A thread of its own looks at the game's main threads and workers about once a millisecond and keeps the last 64 looks. When a
// frame is handed over late, the looks that belong to it go into spikes.bin; so does an ordinary frame now and then, to compare.
// The file holds addresses only. spikes.txt beside it names the threads and says where each module lies.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>
#include <TlHelp32.h>
#include <intrin.h>
#include <spdlog/spdlog.h>

namespace uevr::quad_views {
class SpikeWatch {
public:
    static SpikeWatch& get() { static SpikeWatch* const one = new SpikeWatch{}; return *one; } // Never taken down: its thread runs till the end.

    static constexpr int64_t LONG_NS = 16'000'000, LOADING_NS = 400'000'000; // Longer than the second is a loading screen.
    static constexpr uint32_t ORDINARY_EVERY = 400, MOST_FRAMES = 3000;

    // Whether a frame is written down, by the time since the one before it.
    static constexpr bool wanted(int64_t gap, uint32_t frame) { return gap < LOADING_NS && (gap > LONG_NS || (gap > 0 && frame % ORDINARY_EVERY == 0)); }

    // Which threads are looked at.
    static constexpr bool matters(std::wstring_view name) {
        for (const std::wstring_view part : {L"GameThread", L"RenderThread", L"RHIThread", L"RHISubmission", L"RHIInterrupt", L"Foreground Worker"}) {
            if (name.find(part) != std::wstring_view::npos) { return true; }
        }
        return false;
    }

    void start(const std::filesystem::path& folder) {
        if (m_on.exchange(true)) { return; }
        if (_wfopen_s(&m_file, (folder / "spikes.bin").c_str(), L"wb") != 0 || _wfopen_s(&m_names, (folder / "spikes.txt").c_str(), L"w") != 0) {
            SPDLOG_WARN("[Spikes] The files could not be made");
            return;
        }
        SPDLOG_INFO("[Spikes] Long frames are written down");
        std::thread{[this] { watch(); }}.detach();
    }

    // When a frame is handed to the headset's software.
    void handed() {
        if (!m_on.load(std::memory_order_relaxed)) { return; }
        m_handed.store(now(), std::memory_order_release);
    }

private:
    static constexpr size_t LOOKS = 64, THREADS = 24, STACK = 12 * 1024;
    struct Watched { DWORD id{}; HANDLE handle{}; uint64_t cycles{}; };
    struct Look { uint64_t cycles{}; uintptr_t at{}; uint32_t words{}; bool same{}, there{}; std::array<uintptr_t, STACK / sizeof(uintptr_t)> stack{}; };
    struct Moment { int64_t time{}; uint64_t clock{}; std::array<Look, THREADS> threads{}; };

    static int64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    // The thread is held for some microseconds. Nothing in between may take a lock or memory: the held thread could own it.
    static void look(HANDLE thread, Look& out) {
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        if (SuspendThread(thread) == DWORD(-1)) { return; }
        const bool known = GetThreadContext(thread, &context) != FALSE;
        SIZE_T got{};
        for (size_t want = STACK; known && want >= 1024 && got == 0; want /= 2) {
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(context.Rsp), out.stack.data(), want, &got)) { got = 0; }
        }
        ResumeThread(thread);
        out.at = known ? context.Rip : 0;
        out.words = uint32_t(got / sizeof(uintptr_t));
        out.there = known;
    }

    void find_threads() {
        const auto all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (all == INVALID_HANDLE_VALUE) { return; }
        THREADENTRY32 entry{sizeof(entry)};
        for (auto more = Thread32First(all, &entry); more && m_count < THREADS; more = Thread32Next(all, &entry)) {
            if (entry.th32OwnerProcessID != GetCurrentProcessId() || std::ranges::any_of(m_threads, [&](const Watched& w) { return w.id == entry.th32ThreadID; })) { continue; }
            const auto handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
            if (handle == nullptr) { continue; }
            PWSTR name{};
            if (SUCCEEDED(GetThreadDescription(handle, &name)) && name != nullptr && matters(name)) {
                std::fprintf(m_names, "thread %zu %lu %ls\n", m_count, entry.th32ThreadID, name);
                m_threads[m_count++] = {entry.th32ThreadID, handle, 0};
            } else { CloseHandle(handle); }
            if (name != nullptr) { LocalFree(name); }
        }
        CloseHandle(all);
        find_modules();
        std::fflush(m_names);
    }

    void find_modules() {
        std::array<HMODULE, 1024> modules{};
        DWORD bytes{};
        if (!EnumProcessModules(GetCurrentProcess(), modules.data(), DWORD(sizeof(modules)), &bytes)) { return; }
        const auto count = (std::min)(size_t(bytes) / sizeof(HMODULE), modules.size());
        if (count == m_modules) { return; }
        m_modules = count;
        m_ranges.clear();
        for (size_t i = 0; i < count; ++i) {
            MODULEINFO info{};
            wchar_t path[MAX_PATH]{};
            if (!GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info))) { continue; }
            GetModuleFileNameW(modules[i], path, MAX_PATH);
            const auto base = reinterpret_cast<uintptr_t>(info.lpBaseOfDll);
            m_ranges.emplace_back(base, base + info.SizeOfImage);
            std::fprintf(m_names, "module %llx %lx %ls\n", (unsigned long long)base, info.SizeOfImage, path);
        }
        std::ranges::sort(m_ranges);
    }
    bool in_code(uintptr_t value) const {
        const auto after = std::ranges::upper_bound(m_ranges, value, {}, [](const auto& r) { return r.first; });
        return after != m_ranges.begin() && value < std::prev(after)->second;
    }

    // A frame: its marker, time of hand-over, gap, number of moments. A moment: time, clock, number of looks. A look: thread, 1 if it had not run since
    // the last one, cycles so far, where it is, how many words follow; then each word of its stack that points into a module, with its place.
    void write(int64_t at, int64_t gap) {
        const auto put = [this](const auto& value) { std::fwrite(&value, sizeof(value), 1, m_file); };
        std::vector<const Moment*> moments{};
        for (size_t i = 0; i < LOOKS; ++i) {
            const auto& moment = m_ring[(m_next + i) % LOOKS];
            if (moment.time > at - gap - 14'000'000 && moment.time <= at) { moments.push_back(&moment); } // A frame begins on the game thread before the last one is out.
        }
        put(uint32_t{0x4B495053}); put(uint32_t(moments.size())); put(at); put(gap);
        std::vector<std::pair<uint64_t, uint64_t>> words{};
        for (const auto* const moment : moments) {
            put(moment->time); put(moment->clock); put(uint64_t(m_count));
            for (size_t i = 0; i < m_count; ++i) {
                const auto& look = moment->threads[i];
                words.clear();
                if (look.there && (!look.same || moment == moments.front())) { // Where a thread waits all along is said once.
                    for (size_t w = 0; w < look.words; ++w) { if (in_code(look.stack[w])) { words.emplace_back(w, look.stack[w]); } }
                }
                put(uint32_t(i)); put(uint32_t(look.same ? 1 : look.there ? 0 : 2)); put(look.cycles); put(uint64_t(look.at)); put(uint64_t(words.size()));
                if (!words.empty()) { std::fwrite(words.data(), sizeof(words[0]), words.size(), m_file); }
            }
        }
        std::fflush(m_file);
    }

    void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR spike watch");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); // Asleep nine tenths of the time; late looks would miss the spike.
        const auto timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        m_ring = std::make_unique<Moment[]>(LOOKS);
        int64_t before{}, searched{};
        uint32_t frame{};
        for (;;) {
            if (now() - searched > 10'000'000'000) { find_threads(); searched = now(); }
            LARGE_INTEGER wait{};
            wait.QuadPart = -9000; // 0.9 ms
            if (timer != nullptr && SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(timer, 5); } else { Sleep(1); }
            auto& moment = m_ring[m_next];
            const auto& last = m_ring[(m_next + LOOKS - 1) % LOOKS];
            moment.time = now();
            moment.clock = __rdtsc();
            for (size_t i = 0; i < m_count; ++i) {
                auto& out = moment.threads[i];
                out.there = out.same = false;
                out.words = 0;
                ULONG64 cycles{};
                if (!QueryThreadCycleTime(m_threads[i].handle, &cycles)) { continue; }
                out.cycles = cycles;
                out.same = cycles == m_threads[i].cycles && moment.time - before < 1'000'000'000 && m_looked[i];
                m_threads[i].cycles = cycles;
                if (!out.same) { look(m_threads[i].handle, out); m_looked[i] = out.there; continue; }
                out.there = true;
                out.at = last.threads[i].at;
                out.words = last.threads[i].words;
                std::copy_n(last.threads[i].stack.begin(), out.words, out.stack.begin());
            }
            m_next = (m_next + 1) % LOOKS;
            const auto at = m_handed.load(std::memory_order_acquire);
            if (at == before) { continue; }
            const auto gap = at - before;
            before = at;
            if (m_written < MOST_FRAMES && wanted(gap, ++frame)) { write(at, gap); ++m_written; }
        }
    }

    std::atomic<bool> m_on{};
    std::atomic<int64_t> m_handed{};
    std::FILE* m_file{};
    std::FILE* m_names{};
    std::array<Watched, THREADS> m_threads{};
    std::array<bool, THREADS> m_looked{};
    size_t m_count{}, m_modules{}, m_next{};
    std::vector<std::pair<uintptr_t, uintptr_t>> m_ranges{};
    std::unique_ptr<Moment[]> m_ring{};
    uint32_t m_written{};
};
} // namespace uevr::quad_views
