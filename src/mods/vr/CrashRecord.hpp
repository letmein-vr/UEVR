#pragma once
// What the card was doing when it was reset, as Windows recorded it (DRED). Empty unless that is switched on for the game
// before it starts ("d3dconfig apps --add"). Written to the log once.
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <spdlog/spdlog.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <string>

namespace uevr::crash_record {
inline std::string name_of(const char* a, const wchar_t* w) {
    if (a != nullptr) { return a; }
    std::string out{};
    for (; w != nullptr && *w != 0; ++w) { out += *w < 128 ? char(*w) : '?'; }
    return out.empty() ? "(no name)" : out;
}
inline void write_once(IDXGISwapChain* swapchain) {
    static std::atomic<bool> s_written{};
    Microsoft::WRL::ComPtr<ID3D12Device> device{};
    if (swapchain == nullptr || FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) { return; }
    const auto reason = device->GetDeviceRemovedReason();
    if (SUCCEEDED(reason) || s_written.exchange(true)) { return; }
    spdlog::error("[CrashRecord] The card was reset: {:x}", uint32_t(reason));
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> data{};
    if (FAILED(device.As(&data))) { spdlog::error("[CrashRecord] No record available"); return; }

    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 steps{};
    const auto steps_result = data->GetAutoBreadcrumbsOutput1(&steps);
    spdlog::error("[CrashRecord] Steps: {:x}", uint32_t(steps_result));
    std::map<ID3D12CommandQueue*, uint32_t> shown{};
    uint32_t written = 0, seen = 0;
    for (auto* node = SUCCEEDED(steps_result) ? steps.pHeadAutoBreadcrumbNode : nullptr; node != nullptr && seen < 4000; node = node->pNext, ++seen) {
        const UINT done = node->pLastBreadcrumbValue != nullptr ? *node->pLastBreadcrumbValue : 0, count = node->BreadcrumbCount;
        if (done >= count || count == 0) { continue; }
        ++written;
        if (auto& same = shown[node->pCommandQueue]; done == 0 && ++same > 5) { continue; } // One busy queue must not hide the others.
        std::string ops{};
        for (UINT i = done > 12 ? done - 12 : 0; node->pCommandHistory != nullptr && i < (std::min)(count, done + 6); ++i) {
            ops += (i == done ? " >>" : " ") + std::to_string(int(node->pCommandHistory[i]));
        }
        spdlog::error("[CrashRecord] {} {} of {} | queue {} {:x} | list {} {:x} |{}", done == 0 ? "waiting" : "BROKE OFF", done, count,
            name_of(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW), uintptr_t(node->pCommandQueue),
            name_of(node->pCommandListDebugNameA, node->pCommandListDebugNameW), uintptr_t(node->pCommandList), ops);
        uint32_t texts = 0;
        for (UINT i = 0; done != 0 && node->pBreadcrumbContexts != nullptr && i < node->BreadcrumbContextsCount; ++i) {
            const auto& context = node->pBreadcrumbContexts[i];
            if (context.BreadcrumbIndex + 40 >= done && context.BreadcrumbIndex <= done + 2 && texts++ < 16) {
                spdlog::error("[CrashRecord]    at {}: {}", context.BreadcrumbIndex, name_of(nullptr, context.pContextString));
            }
        }
    }
    for (const auto& [queue, n] : shown) { spdlog::error("[CrashRecord] Queue {:x}: {} lists never started", uintptr_t(queue), n); }
    spdlog::error("[CrashRecord] {} lists seen, {} of them not finished", seen, written);

    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
    const auto fault_result = data->GetPageFaultAllocationOutput1(&fault);
    spdlog::error("[CrashRecord] Bad memory address: {:x} ({:x})", SUCCEEDED(fault_result) ? fault.PageFaultVA : 0, uint32_t(fault_result));
    if (SUCCEEDED(fault_result)) {
        const auto list = [](const char* what, const D3D12_DRED_ALLOCATION_NODE1* node) {
            for (uint32_t n = 0; node != nullptr && n < 24; node = node->pNext, ++n) {
                spdlog::error("[CrashRecord]    {}: {} type {}", what, name_of(node->ObjectNameA, node->ObjectNameW), int(node->AllocationType));
            }
        };
        list("there now", fault.pHeadExistingAllocationNode);
        list("freed lately", fault.pHeadRecentFreedAllocationNode);
    }
    if (const auto log = spdlog::default_logger()) { log->flush(); }
}
} // namespace uevr::crash_record
