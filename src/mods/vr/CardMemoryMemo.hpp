#pragma once
// The game asks Windows how much of the card's memory is free before each batch of work it hands over, some eleven times a frame, and
// each time costs a call into the system on the thread the frame's end waits for. Asked again within a frame's time by the same
// thread, the answer is the last one.
#include <array>
#include <cstdint>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <dxgi1_4.h>

#include <utility/PointerHook.hpp>

namespace uevr::quad_views {
class CardMemoryMemo {
public:
    // An answer is kept this long; what the game does with it (what to throw out when memory runs short) takes many frames.
    static constexpr double KEEP_MS = 8;

    // Once, for good. Any adapter will do: they share their function table.
    static bool install(LUID luid) {
        IDXGIFactory4* factory{};
        IDXGIAdapter3* adapter{};
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { return false; }
        factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
        factory->Release();
        if (adapter == nullptr) { return false; }
        LARGE_INTEGER per_second{};
        QueryPerformanceFrequency(&per_second);
        s_keep = int64_t(double(per_second.QuadPart) * KEEP_MS / 1000);
        auto** slot = &(*reinterpret_cast<void***>(adapter))[14]; // IDXGIAdapter3::QueryVideoMemoryInfo
        s_original = reinterpret_cast<Query>(*slot);
        static PointerHook* hook = new PointerHook(slot, reinterpret_cast<void*>(&query)); // Stays.
        adapter->Release();
        return hook != nullptr;
    }

private:
    using Query = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter3*, UINT, DXGI_MEMORY_SEGMENT_GROUP, DXGI_QUERY_VIDEO_MEMORY_INFO*);
    struct Answer { IDXGIAdapter3* adapter{}; int64_t at{}; DXGI_QUERY_VIDEO_MEMORY_INFO info{}; };

    static HRESULT STDMETHODCALLTYPE query(IDXGIAdapter3* adapter, UINT node, DXGI_MEMORY_SEGMENT_GROUP group, DXGI_QUERY_VIDEO_MEMORY_INFO* info) {
        static thread_local std::array<Answer, 2> answers{}; // Each thread its own: no lock.
        if (node != 0 || uint32_t(group) >= answers.size() || info == nullptr) { return s_original(adapter, node, group, info); }
        auto& answer = answers[group];
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (answer.adapter == adapter && now.QuadPart - answer.at < s_keep) { *info = answer.info; return S_OK; }
        const auto result = s_original(adapter, node, group, info);
        answer = SUCCEEDED(result) ? Answer{adapter, now.QuadPart, *info} : Answer{};
        return result;
    }

    static inline Query s_original{};
    static inline int64_t s_keep{};
};
} // namespace uevr::quad_views
