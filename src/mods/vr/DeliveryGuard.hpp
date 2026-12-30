#pragma once
// OFXR-Bridge gives SteamVR a queue of its own. With frame generation off it drops pictures that a newer one has overtaken, and
// SteamVR hands their images and command lists out again at once, although the card may not have got to its short job for them yet:
//  - SteamVR clears the memory of a command list that still has to run,
//  - the bridge copies into an image on UEVR's queue while SteamVR's job for it is open on the other queue.
// Windows' checker names both, only with the real SteamVR. Here the first waits for the card, and the second is put in order on the card.
// The wait is for the very jobs that were written into the memory being cleared, not for all of SteamVR's: waiting for all took 5.7 of
// 10 s with generation off, and 36 of 90 pictures arrived. Whose memory a job used is known from the list's own Reset, which
// CommandListHooks.hpp tells us of (there with quad views). A list that was not seen there counts for every memory, as all did before. (A first try went by the order of the calls on a thread. With two lists written before either
// was handed over it lost the second, whose memory was then cleared too early, and the card hung again.)
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include "d3d12/ComPtr.hpp"

namespace uevr::delivery_guard {
class Guard {
public:
    static Guard& get() { static auto* const instance = new Guard{}; return *instance; } // Never destroyed, queues outlive us.

    // Before anything is submitted. Two cheap looks for all but the bridge's own threads.
    void before_execute(ID3D12CommandQueue* queue) {
        const auto value = m_value.load(std::memory_order_acquire);
        if (value == 0 || queue == m_delivery.load(std::memory_order_acquire) || !bridge_thread()) { return; }
        if (m_fence->GetCompletedValue() >= value || (part() & 1) == 0) { return; }
        queue->Wait(m_fence.Get(), value); // Signalled before it was published, so nothing can wait for ever.
        ++m_ordered;
    }
    void after_execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        if (queue != m_delivery.load(std::memory_order_acquire)) {
            if (m_delivery.load(std::memory_order_acquire) != nullptr || !is_delivery(queue) || !start(queue)) { return; }
        }
        std::scoped_lock _{m_mutex};
        const auto next = m_value.load(std::memory_order_relaxed) + 1;
        if (SUCCEEDED(queue->Signal(m_fence.Get(), next))) {
            m_value.store(next, std::memory_order_release);
            for (UINT i = 0; i < count; ++i) {
                // Known for one time only: the address may belong to another list later, and a list handed over twice is then an unknown one.
                if (const auto it = m_lists.find(lists[i]); it != m_lists.end()) { m_last_job[it->second] = next; m_lists.erase(it); } else { m_unknown_job = next; ++m_unknown; }
            }
        }
        tell();
    }

    // Every list of the game comes by here too. SteamVR's are known by their memory, which it cleared before.
    void on_list_reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator) {
        if (!is_steamvrs(allocator)) { return; }
        std::scoped_lock _{m_mutex};
        m_lists[list] = allocator;
    }

    // For frames that go straight to SteamVR (HeadsetPath.hpp): it still works on the bridge's queue, and we write on ours.
    bool known() const { return m_delivery.load(std::memory_order_acquire) != nullptr; }
    void ours_after_steamvrs(ID3D12CommandQueue* ours) { // Before we write into an image it may still be reading.
        const auto value = m_value.load(std::memory_order_acquire);
        if (value != 0 && ours != nullptr && ours != m_delivery.load() && m_fence->GetCompletedValue() < value) { ours->Wait(m_fence.Get(), value); }
    }
    void steamvrs_after_ours(ID3D12CommandQueue* ours) { // Our writing is handed over. Signalled first, so nothing can wait for ever.
        auto* const delivery = m_delivery.load(std::memory_order_acquire);
        if (delivery == nullptr || ours == nullptr || ours == delivery) { return; }
        std::scoped_lock _{m_ours_mutex};
        if (m_ours == nullptr) {
            d3d12::ComPtr<ID3D12Device> device{};
            if (FAILED(ours->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_ours)))) { spdlog::error("[DeliveryGuard] No fence for our own pictures"); return; }
        }
        if (SUCCEEDED(ours->Signal(m_ours.Get(), m_ours_value + 1))) { delivery->Wait(m_ours.Get(), ++m_ours_value); }
    }

    void test_as_steamvr(uintptr_t begin, uintptr_t end) { m_test_begin = begin; m_test_end = end; } // Tests: the module that plays SteamVR.
    uint32_t waits() const { return m_waited.load(); }

private:
    using Reset = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandAllocator*);
    static constexpr size_t RESET = 8;
    static int part() { // Test runs: 1 = only the order on the card, 2 = only the wait, 0 = neither.
        static const int s_part = [] { wchar_t t[8]{}; return GetEnvironmentVariableW(L"UEVR_TEST_GUARD", t, 8) != 0 ? _wtoi(t) : 3; }();
        return s_part;
    }

    // Asked once per queue: without the bridge none is ever found, and every submission of the game comes by here.
    bool is_delivery(ID3D12CommandQueue* queue) {
        for (auto& known : m_others) { if (known.load(std::memory_order_relaxed) == queue) { return false; } }
        wchar_t name[64]{};
        UINT size = sizeof(name) - sizeof(wchar_t);
        if (SUCCEEDED(queue->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name)) && std::wstring_view{name} == L"OFXR real OpenXR delivery only") { return true; }
        m_others[m_next_other.fetch_add(1) % m_others.size()].store(queue, std::memory_order_relaxed);
        return false;
    }
    bool start(ID3D12CommandQueue* queue) {
        std::scoped_lock _{m_mutex};
        if (m_failed || m_delivery.load() != nullptr) { return m_delivery.load() == queue; }
        m_failed = true; // Until all is there.
        d3d12::ComPtr<ID3D12Device> device{};
        d3d12::ComPtr<ID3D12CommandAllocator> sample{};
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sample)))) { spdlog::error("[DeliveryGuard] Could not be set up"); return false; }
        if (const auto steamvr = (uintptr_t)GetModuleHandleW(L"vrclient_x64.dll"); steamvr != 0) {
            const auto* const nt = (const IMAGE_NT_HEADERS*)(steamvr + ((const IMAGE_DOS_HEADER*)steamvr)->e_lfanew);
            m_steamvr = steamvr; m_steamvr_end = steamvr + nt->OptionalHeader.SizeOfImage;
        } else { m_steamvr = m_test_begin; m_steamvr_end = m_test_end; }
        if (m_steamvr != 0) {
            auto** const slot = &(*(void***)sample.Get())[RESET];
            DWORD old{};
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                m_reset = (Reset)*slot;
                InterlockedExchangePointer(slot, (void*)&on_reset);
                VirtualProtect(slot, sizeof(void*), old, &old);
            }
        }
        m_failed = false;
        m_delivery.store(queue, std::memory_order_release);
        spdlog::info("[DeliveryGuard] On, SteamVR's command lists {}", m_reset != nullptr ? "too" : "NOT covered");
        return true;
    }
    static HRESULT STDMETHODCALLTYPE on_reset(ID3D12CommandAllocator* allocator) {
        const auto from = (uintptr_t)_ReturnAddress();
        auto& self = get();
        if (from >= self.m_steamvr && from < self.m_steamvr_end) { self.wait_for_card(allocator); }
        return self.m_reset(allocator);
    }
    bool is_steamvrs(ID3D12CommandAllocator* allocator) const {
        const auto n = std::min<size_t>(m_memories.load(std::memory_order_acquire), m_memory.size());
        for (size_t i = 0; i < n; ++i) { if (m_memory[i].load(std::memory_order_relaxed) == allocator) { return true; } }
        return false;
    }
    void wait_for_card(ID3D12CommandAllocator* allocator) {
        if (!is_steamvrs(allocator)) { // One too many is not noted: its lists stay unknown ones.
            std::scoped_lock _{m_mutex};
            if (const auto n = m_memories.load(); n < m_memory.size()) { m_memory[n].store(allocator, std::memory_order_relaxed); m_memories.store(n + 1, std::memory_order_release); }
        }
        auto value = m_value.load(std::memory_order_acquire);
        if (value != 0) {
            std::scoped_lock _{m_mutex};
            const auto it = m_last_job.find(allocator);
            const auto own = it != m_last_job.end() ? it->second : 0;
            const auto needed = own > m_unknown_job ? own : m_unknown_job;
            m_spared += m_fence->GetCompletedValue() < value && m_fence->GetCompletedValue() >= needed;
            value = needed;
        }
        if (value == 0 || m_fence->GetCompletedValue() >= value || (part() & 2) == 0) { return; }
        static thread_local const HANDLE s_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const auto begun = std::chrono::steady_clock::now();
        if (s_event == nullptr || FAILED(m_fence->SetEventOnCompletion(value, s_event))) { return; }
        // The event may still get the signal of an earlier wait that gave up: only the fence says that it is done.
        while (m_fence->GetCompletedValue() < value) {
            const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begun).count();
            if (spent >= 100 || WaitForSingleObject(s_event, DWORD(100 - spent)) != WAIT_OBJECT_0) { ++m_gave_up; break; }
        }
        const auto us = (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begun).count();
        ++m_waited; m_waited_us += us;
        for (auto old = m_longest.load(); old < us && !m_longest.compare_exchange_weak(old, us);) {}
    }
    // A thread that the bridge began: the outermost module of its calls that is not Windows'.
    static bool bridge_thread() {
        static thread_local int s_is = -1;
        if (s_is >= 0) { return s_is == 1; }
        void* frames[48]{};
        const auto count = RtlCaptureStackBackTrace(1, 48, frames, nullptr);
        s_is = 0;
        for (int i = int(count) - 1; i >= 0; --i) {
            HMODULE module{};
            wchar_t path[MAX_PATH]{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &module) || GetModuleFileNameW(module, path, MAX_PATH) == 0) { continue; }
            const std::wstring_view all{path};
            const auto name = all.substr(all.find_last_of(L'\\') + 1);
            if (_wcsnicmp(name.data(), L"ntdll", 5) == 0 || _wcsnicmp(name.data(), L"kernel", 6) == 0 || _wcsnicmp(name.data(), L"ucrtbase", 8) == 0) { continue; }
            s_is = _wcsnicmp(name.data(), L"XR_APILAYER_XRFrameBridge", 25) == 0 ? 1 : 0;
            break;
        }
        return s_is == 1;
    }
    void tell() { // Under the lock.
        const auto now = std::chrono::steady_clock::now();
        if (now < m_next_tell) { return; }
        m_next_tell = now + std::chrono::seconds(m_told++ < 5 ? 2 : 10);
        spdlog::info("[DeliveryGuard] {} jobs of SteamVR; put in order {}, waited for {} ({:.1f} ms in all, longest {} us, gave up {}); {} waits not needed, {} lists unknown", m_value.load(), m_ordered.load(), m_waited.load(), m_waited_us.load() / 1000.0, m_longest.load(), m_gave_up.load(), m_spared.load(), m_unknown.load());
    }

    std::mutex m_mutex{}, m_ours_mutex{};
    d3d12::ComPtr<ID3D12Fence> m_ours{};
    UINT64 m_ours_value{};
    bool m_failed{};
    std::atomic<ID3D12CommandQueue*> m_delivery{};
    std::array<std::atomic<ID3D12CommandQueue*>, 16> m_others{};
    std::atomic<uint32_t> m_next_other{};
    d3d12::ComPtr<ID3D12Fence> m_fence{};
    std::atomic<UINT64> m_value{};
    Reset m_reset{};
    uintptr_t m_steamvr{}, m_steamvr_end{}, m_test_begin{}, m_test_end{};
    std::unordered_map<const void*, ID3D12CommandAllocator*> m_lists{}; // Written, not handed over yet: the memory each one lies in.
    std::unordered_map<ID3D12CommandAllocator*, UINT64> m_last_job{};
    std::array<std::atomic<ID3D12CommandAllocator*>, 128> m_memory{};
    std::atomic<size_t> m_memories{};
    UINT64 m_unknown_job{};
    std::atomic<uint32_t> m_spared{}, m_unknown{};
    std::atomic<uint32_t> m_ordered{}, m_waited{}, m_longest{}, m_gave_up{};
    std::atomic<uint64_t> m_waited_us{};
    std::chrono::steady_clock::time_point m_next_tell{};
    uint32_t m_told{};
};
} // namespace uevr::delivery_guard
