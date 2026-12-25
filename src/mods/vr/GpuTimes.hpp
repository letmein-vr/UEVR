#pragma once
// What the graphics card did for this program: how long its busiest engine ran, and how much of its memory is in use.
// Windows keeps both (Task Manager shows the same), so nothing is added to the frame itself.
#include <algorithm>
#include <cstdint>
#include <optional>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <dxgi1_4.h>
typedef LONG NTSTATUS;
#include <d3dkmthk.h>

#include "WarpChoice.hpp"

namespace uevr::quad_views {
class GpuTimes {
public:
    struct Sample { double running_ms{}, all_ms{}; uint64_t used{}, budget{}, shared{}; bool stands_in{}; }; // Both times only ever grow; all_ms: every program, on the engine this one uses most.

    std::optional<Sample> sample(LUID adapter) {
        if (!m_opened) {
            m_opened = true;
            const auto gdi = GetModuleHandleW(L"gdi32.dll");
            m_query = gdi != nullptr ? reinterpret_cast<Query>(GetProcAddress(gdi, "D3DKMTQueryStatistics")) : nullptr;
            IDXGIFactory4* factory{};
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                factory->EnumAdapterByLuid(adapter, IID_PPV_ARGS(&m_adapter)); // Kept for good.
                factory->Release();
            }
            D3DKMT_QUERYSTATISTICS q{};
            q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
            q.AdapterLuid = adapter;
            if (m_query != nullptr && m_query(&q) >= 0) { m_nodes = (std::min)(q.QueryResult.AdapterInformation.NodeCount, 64ul); }
        }
        Sample out{};
        // Each question to Windows takes a tenth of a millisecond or more, and there are two for each of the card's engines. Asked
        // every frame, only the busiest engine is looked at; the others, and the memory, twice a second.
        const auto now = GetTickCount64();
        const bool all_of_it = now - m_looked > 500;
        if (all_of_it) { m_looked = now; }
        const auto busiest = ULONG(m_clock.busiest());
        for (ULONG node = 0; node < m_nodes; ++node) {
            if (!all_of_it && node != busiest) { continue; }
            D3DKMT_QUERYSTATISTICS q{};
            q.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
            q.AdapterLuid = adapter;
            q.hProcess = GetCurrentProcess();
            q.QueryProcessNode.NodeId = node;
            const bool counted = m_query(&q) >= 0;
            const double ours = double(q.QueryResult.ProcessNodeInformation.RunningTime.QuadPart) / 10000.0;
            q = {};
            q.Type = D3DKMT_QUERYSTATISTICS_NODE;
            q.AdapterLuid = adapter;
            q.QueryNode.NodeId = node;
            std::optional<double> all{};
            if (m_query(&q) >= 0) { all = double(q.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart + q.QueryResult.NodeInformation.SystemInformation.RunningTime.QuadPart) / 10000.0; }
            m_clock.read(node, counted ? std::optional{ours} : std::nullopt, all);
        }
        m_clock.finish();
        out.running_ms = m_clock.ours();
        out.all_ms = m_clock.all();
        out.stands_in = m_clock.stands_in();
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        if (!all_of_it && m_memory) { out.used = m_memory->used; out.budget = m_memory->budget; out.shared = m_memory->shared; return out; }
        if (m_adapter == nullptr || FAILED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
            FAILED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared))) { return std::nullopt; }
        out.used = local.CurrentUsage;
        out.budget = local.Budget;
        out.shared = shared.CurrentUsage;
        m_memory = out;
        return out;
    }

    static GpuTimes& get() { static GpuTimes times{}; return times; }

private:
    using Query = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
    bool m_opened{};
    Query m_query{};
    IDXGIAdapter3* m_adapter{};
    ULONG m_nodes{};
    CardClock m_clock{};
    ULONGLONG m_looked{};
    std::optional<Sample> m_memory{};
};
} // namespace uevr::quad_views
