#pragma once
// Who waits for whom on the card. Only with OFXR-Bridge, to find out why the card stands still and is reset: every wait and
// signal of every queue is remembered for a moment, and when one is not met for a while the log gets all that are open.
// It must look before the reset: after it every fence reads as done.
#include <windows.h>
#include <d3d12.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "d3d12/ComPtr.hpp"

namespace uevr::quad_views {
class QueueWatch {
public:
    static QueueWatch& get() { static auto* const instance = new QueueWatch{}; return *instance; } // Never destroyed, queues outlive us.

    // All queues of one kind share a table; copy and compute queues use the same one as direct queues.
    void install(ID3D12CommandQueue* queue) {
        if (queue == nullptr || m_wait != nullptr) { return; }
        auto** const table = *(void***)queue;
        m_signal = (Fn)table[SIGNAL];
        m_wait = (Fn)table[WAIT];
        if (!write(&table[SIGNAL], (void*)&on_signal) || !write(&table[WAIT], (void*)&on_wait)) { spdlog::error("[QueueWatch] Could not hook the queues"); return; }
        std::thread{[this] { watch(); }}.detach();
        spdlog::info("[QueueWatch] Watching what the queues wait for");
    }

private:
    static constexpr size_t SIGNAL = 14, WAIT = 15, KEPT = 2048;
    using Clock = std::chrono::steady_clock;
    using Fn = HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
    struct Entry { uint64_t number{}; Clock::time_point at{}; ID3D12CommandQueue* queue{}; d3d12::ComPtr<ID3D12Fence> fence{}; UINT64 value{}; DWORD thread{}; bool wait{}; };

    static bool write(void** slot, void* value) {
        DWORD old{};
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) { return false; }
        InterlockedExchangePointer(slot, value);
        VirtualProtect(slot, sizeof(void*), old, &old);
        return true;
    }
    static HRESULT STDMETHODCALLTYPE on_signal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) { get().note(queue, fence, value, false); return get().m_signal(queue, fence, value); }
    static HRESULT STDMETHODCALLTYPE on_wait(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) { get().note(queue, fence, value, true); return get().m_wait(queue, fence, value); }

    void note(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, bool wait) {
        if (fence == nullptr) { return; }
        d3d12::ComPtr<ID3D12Fence> last{fence}; // What falls out of the ring is let go after the lock.
        std::scoped_lock _{m_mutex};
        auto& e = m_ring[m_next % KEPT];
        e.number = m_next++; e.at = Clock::now(); e.queue = queue; e.value = value; e.thread = GetCurrentThreadId(); e.wait = wait;
        std::swap(e.fence, last);
        count(queue, fence, value, wait, e.at);
    }
    // Waits given to the card before anyone gave it the signal: with the card's own scheduling such a wait can block what should end it.
    void count(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, bool wait, Clock::time_point at) {
        if (m_pairs.size() > 400 || m_signalled.size() > 4000) { return; }
        auto& newest = m_signalled[fence];
        if (!wait) {
            newest = std::max(newest, value);
            for (auto i = m_early.begin(); i != m_early.end();) {
                if (i->fence != fence || i->value > value) { ++i; continue; }
                auto& pair = m_pairs[{i->queue, fence}];
                pair.by = queue; pair.longest = std::max(pair.longest, std::chrono::duration<double, std::milli>(at - i->at).count());
                i = m_early.erase(i);
            }
            return;
        }
        auto& pair = m_pairs[{queue, fence}];
        ++pair.waits;
        if (newest < value && fence->GetCompletedValue() < value) { ++pair.early; if (m_early.size() < 200) { m_early.push_back({queue, fence, value, at}); } }
    }
    void tell_counts() {
        std::vector<std::string> lines{};
        {
            std::scoped_lock _{m_mutex};
            for (const auto& [key, pair] : m_pairs) {
                if (pair.waits < 20 && pair.early == 0) { continue; }
                lines.push_back(fmt::format("queue {:x} '{}' waits on fence {:x}: {} times, {} before its signal was given (by {:x} '{}', up to {:.2f} ms later)", uintptr_t(key.first), name_of(key.first), uintptr_t(key.second),
                    pair.waits, pair.early, uintptr_t(pair.by), name_of(pair.by), pair.longest));
            }
            m_pairs.clear();
        }
        for (const auto& line : lines) { spdlog::info("[QueueWatch] Last 10 s: {}", line); }
    }
    static std::string name_of(ID3D12Object* object) {
        wchar_t text[96]{};
        UINT size = sizeof(text) - sizeof(wchar_t);
        std::string out{};
        if (object != nullptr && SUCCEEDED(object->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, text))) { for (auto* c = text; *c != 0; ++c) { out += *c < 128 ? char(*c) : '?'; } }
        return out;
    }
    void watch() {
        uint32_t reports{};
        auto quiet_until = Clock::time_point{};
        auto next_counts = Clock::now() + std::chrono::seconds(10);
        while (reports < 30) {
            Sleep(50);
            const auto now = Clock::now();
            if (now > next_counts) { next_counts = now + std::chrono::seconds(10); tell_counts(); }
            if (now < quiet_until) { continue; }
            std::vector<Entry> all{};
            {
                std::scoped_lock _{m_mutex};
                bool late{};
                for (const auto& e : m_ring) { late |= e.fence != nullptr && now - e.at > std::chrono::milliseconds(200) && e.fence->GetCompletedValue() < e.value; }
                if (!late) { continue; }
                for (const auto& e : m_ring) { if (e.fence != nullptr) { all.push_back(e); } }
            }
            std::sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.number < b.number; });
            ++reports;
            quiet_until = now + std::chrono::seconds(1);
            const auto ms = [&](const Entry& e) { return std::chrono::duration_cast<std::chrono::milliseconds>(now - e.at).count(); };
            spdlog::warn("[QueueWatch] Not met for over 200 ms, report {}:", reports);
            uint32_t lines{};
            for (const auto& e : all) {
                const auto done = e.fence->GetCompletedValue();
                if (done >= e.value || lines++ >= 50) { continue; }
                std::string by{};
                if (e.wait) { // The first signal that would let it go on.
                    by = ", nobody here has signalled that";
                    for (const auto& s : all) {
                        if (!s.wait && s.fence == e.fence && s.value >= e.value) { by = fmt::format(", signalled by #{} on {:x}", s.number, uintptr_t(s.queue)); break; }
                    }
                }
                spdlog::warn("[QueueWatch]   #{} {} ms ago, thread {}: queue {:x} '{}' {} fence {:x} '{}' for {}, it is at {}{}", e.number, ms(e), e.thread, uintptr_t(e.queue), name_of(e.queue),
                    e.wait ? "WAITS on" : "signals", uintptr_t(e.fence.Get()), name_of(e.fence.Get()), e.value, done, by);
            }
            if (const auto log = spdlog::default_logger()) { log->flush(); }
        }
    }

    Fn m_signal{}, m_wait{};
    std::mutex m_mutex{};
    uint64_t m_next{};
    std::array<Entry, KEPT> m_ring{};
    struct Pair { uint32_t waits{}, early{}; ID3D12CommandQueue* by{}; double longest{}; };
    struct Early { ID3D12CommandQueue* queue{}; ID3D12Fence* fence{}; UINT64 value{}; Clock::time_point at{}; };
    std::map<std::pair<ID3D12CommandQueue*, ID3D12Fence*>, Pair> m_pairs{};
    std::map<ID3D12Fence*, UINT64> m_signalled{};
    std::vector<Early> m_early{};
};
} // namespace uevr::quad_views
