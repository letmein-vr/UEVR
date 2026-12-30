#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#include <Windows.h>
#include <d3d12.h>
#include <spdlog/spdlog.h>

#include "DeliveryGuard.hpp"
#include "d3d12/ComPtr.hpp"

// Finds the queue the game draws on, and keeps it from drawing the next frame over the image UEVR is still copying.
//
// UEVR works on the queue the swapchain presents from. With a frame generation swapchain (FSR, XeSS or Streamline, also with
// frame generation switched off) that is not the game's own queue. The swapchain makes its queue wait for the game's, but
// nothing makes the game's wait for UEVR: when UEVR's work starts late, it reads the next frame: the other eye's in AFR/AFW, a newer
// or half drawn one in native stereo.
namespace vrmod {
class GameQueue {
public:
    static GameQueue& get() {
        // Never destroyed: the game can still submit while the process shuts down.
        static auto* instance = new GameQueue{};
        return *instance;
    }

    // All direct queues share one vtable.
    void install(ID3D12CommandQueue* queue) {
        if (queue == nullptr || m_original != nullptr) {
            return;
        }

        constexpr size_t EXECUTE_COMMAND_LISTS = 10;
        auto* slot = &(*(ExecuteFn**)queue)[EXECUTE_COMMAND_LISTS];
        DWORD old_protect{};
        if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old_protect)) {
            spdlog::error("[GameQueue] Could not hook the command queue");
            return;
        }
        m_original = *slot;
        InterlockedExchangePointer((void**)slot, (void*)&hooked_execute);
        VirtualProtect(slot, sizeof(*slot), old_protect, &old_protect);
        spdlog::info("[GameQueue] Watching the command queues");
    }

    // Around UEVR's work in a Present, on the same thread. `on_games_queue`: do that work on the game's own queue. The game then
    // has nothing to wait for; the card stood still about 0.3 ms a frame for going to the other queue and back.
    void begin_present(bool on_games_queue = false) {
        s_in_present = true;
        m_on_games_queue = on_games_queue && m_game_queue != nullptr && !m_failed;
        m_waited = false;
        m_present_open = true;
    }

    // The queue for a command list of UEVR's. Presenting thread.
    ID3D12CommandQueue* queue_for(ID3D12CommandQueue* present_queue, bool draws_to_window) {
        if (!s_in_present || draws_to_window || !m_on_games_queue || m_game_queue.Get() == present_queue) {
            return present_queue;
        }
        if (!m_waited && m_window_fence != nullptr) { // The menu was drawn on the other queue, long ago: after the last frame.
            m_game_queue->Wait(m_window_fence.Get(), m_window_value);
        }
        m_waited = true;
        return m_game_queue.Get();
    }

    // The list is submitted and its fence signalled on `queue`.
    void submitted(ID3D12CommandQueue* queue, ID3D12CommandQueue* present_queue, ID3D12Fence* fence, UINT64 value) {
        if (queue != present_queue) {
            present_queue->Wait(fence, value); // The headset's software and the menu go on from there.
        } else if (s_in_present || GetCurrentThreadId() == m_present_thread) {
            m_window_fence = fence;
            m_window_value = value;
        }
    }

    // queue = the one UEVR has submitted its work to.
    void end_present(ID3D12Device* device, ID3D12CommandQueue* queue) {
        s_in_present = false;
        m_present_open = false;
        m_present_thread = GetCurrentThreadId();
        if (m_original == nullptr || device == nullptr || queue == nullptr) {
            return;
        }

        if (device != m_device) { // a new device: everything of the old one is void
            m_device = device;
            m_game_queue.Reset();
            m_window_fence.Reset();
            m_on_games_queue = false;
            m_fence.Reset();
            m_fence_value = 0;
            m_presents = 0;
            m_failed = false;
            std::scoped_lock _{m_mutex};
            m_entries = {};
        }

        if (++m_presents >= 60) {
            find_game_queue(queue);
        }
        if (m_game_queue == nullptr || m_game_queue.Get() == queue || m_on_games_queue) {
            return;
        }

        if (m_fence == nullptr && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) {
            spdlog::error("[GameQueue] Could not make a fence");
            m_failed = true;
        }
        if (m_failed) {
            return;
        }

        // The signal is queued before the wait, so that the game's queue can not end up waiting for nothing.
        if (SUCCEEDED(queue->Signal(m_fence.Get(), ++m_fence_value))) {
            m_game_queue->Wait(m_fence.Get(), m_fence_value);
        }
    }

private:
    using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

    struct Entry {
        ID3D12CommandQueue* queue{};
        DWORD thread{};
        uint32_t lists{};
        uint32_t during_present{};
    };

    static void STDMETHODCALLTYPE hooked_execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        auto& self = get();
        if (!s_in_present && count != 0 && lists != nullptr && lists[0] != nullptr && lists[0]->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            self.note(queue, count);
        }
        auto& guard = uevr::delivery_guard::Guard::get();
        guard.before_execute(queue);
        self.m_original(queue, count, lists);
        guard.after_execute(queue, count, lists);
    }

    void note(ID3D12CommandQueue* queue, UINT count) {
        const bool during_present = m_present_open;
        const auto thread = GetCurrentThreadId();
        std::scoped_lock _{m_mutex};
        Entry* same_queue{};
        for (auto& entry : m_entries) {
            if (entry.queue == nullptr) {
                entry.queue = queue;
                entry.thread = thread;
            }
            if (entry.queue == queue && entry.thread == thread) {
                entry.lists += count;
                entry.during_present += during_present ? count : 0;
                return;
            }
            same_queue = entry.queue == queue ? &entry : same_queue;
        }
        if (same_queue != nullptr) { // too many threads to list
            same_queue->lists += count;
            same_queue->during_present += during_present ? count : 0;
        }
    }

    // The game submits far more than anything else in the process.
    void find_game_queue(ID3D12CommandQueue* present_queue) {
        std::array<Entry, 12> entries{};
        {
            std::scoped_lock _{m_mutex};
            std::swap(entries, m_entries);
        }

        ID3D12CommandQueue* busiest{};
        uint32_t most = 0, current = 0;
        for (const auto& entry : entries) {
            uint32_t lists = 0;
            for (const auto& other : entries) {
                lists += other.queue == entry.queue ? other.lists : 0;
            }
            if (entry.queue != nullptr && lists > most) {
                busiest = entry.queue;
                most = lists;
            }
            current = entry.queue != nullptr && entry.queue == m_game_queue.Get() ? lists : current;
        }

        // Loading screens can be busy on another queue for a moment, so only a clear change counts.
        if (current != 0 && most <= current * 2) {
            busiest = m_game_queue.Get();
        }

        if (busiest != nullptr && (busiest != m_game_queue.Get() || present_queue != m_logged_present_queue)) {
            spdlog::info("[GameQueue] The game draws on {:x}, UEVR on {:x}: {}", (uintptr_t)busiest, (uintptr_t)present_queue,
                busiest == present_queue ? "same queue" : "DIFFERENT queues, the game now waits for UEVR's copy");
            for (const auto& entry : entries) {
                if (entry.queue != nullptr) {
                    spdlog::info("[GameQueue]   queue {:x} thread {}: {} lists in {} presents, {} of them during UEVR's work", (uintptr_t)entry.queue,
                        entry.thread, entry.lists, m_presents, entry.during_present);
                }
            }
            spdlog::info("[GameQueue]   Present thread {}", GetCurrentThreadId());
            m_game_queue = busiest;
            m_logged_present_queue = present_queue;
        }

        // What the game submits before UEVR is done does not wait for it.
        for (const auto& entry : entries) {
            if (!m_logged_overlap && m_game_queue != nullptr && entry.queue == m_game_queue.Get() && entry.during_present != 0) {
                m_logged_overlap = true;
                spdlog::warn("[GameQueue] The game submitted {} of {} lists during UEVR's work in {} presents, thread {}", entry.during_present,
                    entry.lists, m_presents, entry.thread);
            }
        }
        m_presents = 0;
    }

    static inline thread_local bool s_in_present{};

    ExecuteFn m_original{};
    ID3D12Device* m_device{}; // only compared
    bool m_logged_overlap{};
    d3d12::ComPtr<ID3D12CommandQueue> m_game_queue{};
    ID3D12CommandQueue* m_logged_present_queue{};
    d3d12::ComPtr<ID3D12Fence> m_fence{};
    UINT64 m_fence_value{};
    d3d12::ComPtr<ID3D12Fence> m_window_fence{}; // Of the last list on the queue that presents. Presenting thread only, like the next four.
    UINT64 m_window_value{};
    DWORD m_present_thread{};
    bool m_on_games_queue{};
    bool m_waited{};
    uint32_t m_presents{};
    bool m_failed{};
    std::atomic<bool> m_present_open{};
    std::mutex m_mutex{};
    std::array<Entry, 12> m_entries{};
};
}
