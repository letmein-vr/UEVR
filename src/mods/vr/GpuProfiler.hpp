#pragma once
// Times every step a few frames give the graphics card: each compute dispatch, and each stretch of draws into the same
// targets and viewport. A timestamp goes before every step; its time runs until the next one in the same command list.
// It also notes when the CPU submits each list, and the queue's waits, so an idle card can be told from hidden work.
// Only on request (automated tests), as it slows those frames down. Fed by CommandListHooks.hpp and the frame end.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace uevr::quad_views {
class GpuProfiler {
public:
    enum Kind : uint8_t { DISPATCH, DISPATCH_INDIRECT, DRAWS, END, START };
    static constexpr uint32_t FRAMES = 3, LONG_FRAMES = 40, STEPS = 200000, SETTLE = 90;

    static GpuProfiler& get() { static auto& instance = *new GpuProfiler{}; return instance; }
    // each_draw: also every single draw of the main pass. lists_only: just each list's start and end, which hardly slows anything, over more frames.
    void request(std::filesystem::path file, bool each_draw, bool lists_only = false) { std::scoped_lock _{m_mutex}; if (m_phase == 0) { m_file = std::move(file); m_each_draw = each_draw; m_lists_only = lists_only; m_frames = lists_only ? LONG_FRAMES : FRAMES; m_phase = 1; } }
    // Something the processor does now, by a letter, with the thread that does it.
    void mark(char kind, uint64_t value = 0) { if (active()) { const auto t = now(); note({kind, t, t, reinterpret_cast<const void*>(uintptr_t(GetCurrentThreadId())), value}); } }
    bool active() const { return m_active.load(std::memory_order_acquire); }

    void on_reset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* p) { // After the list's own reset.
        if (!active()) { return; }
        { std::scoped_lock _{m_mutex}; m_lists[list] = {p}; }
        step(list, START);
    }
    void on_pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* p) { if (active()) { std::scoped_lock _{m_mutex}; m_lists[list].pipeline = p; } }
    void on_viewport(ID3D12GraphicsCommandList* list, UINT n, const D3D12_VIEWPORT* v) {
        if (!active() || n == 0 || v == nullptr) { return; }
        std::scoped_lock _{m_mutex};
        auto& s = m_lists[list];
        if (s.x != uint32_t(v->TopLeftX) || s.y != uint32_t(v->TopLeftY) || s.w != uint32_t(v->Width)) { s.drawing = false; }
        s.x = uint32_t(v->TopLeftX); s.y = uint32_t(v->TopLeftY); s.w = uint32_t(v->Width);
    }
    void on_targets(ID3D12GraphicsCommandList* list, UINT n, bool depth) {
        if (!active()) { return; }
        std::scoped_lock _{m_mutex};
        auto& s = m_lists[list];
        s.drawing = false; s.targets = n * 2 + depth;
    }
    void step(ID3D12GraphicsCommandList* list, Kind kind, uint32_t x = 0, uint32_t y = 0, uint32_t z = 0) {
        if (!active() || (m_lists_only && kind != START && kind != END)) { return; }
        const auto type = list->GetType();
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) { return; } // Others need their own kind of heap.
        uint32_t at{};
        {
            std::scoped_lock _{m_mutex};
            auto& s = m_lists[list];
            if (kind == DRAWS && s.drawing && !(m_each_draw && s.targets >= 10)) { return; }
            if (kind == END && !s.used) { return; }
            if (m_steps.size() >= STEPS || m_heap == nullptr) { return; }
            if (!s.used) { s.serial = ++m_serial; s.used = true; }
            s.drawing = kind == DRAWS;
            at = uint32_t(m_steps.size());
            m_steps.push_back({s.serial, kind, uint8_t(type), s.pipeline, kind == DRAWS ? s.x : x, kind == DRAWS ? s.y : y, kind == DRAWS ? s.w : z, s.targets});
            if (kind == END) { m_closed[list] = s.serial; m_lists.erase(list); }
        }
        list->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, at);
    }
    // At every frame's end. True when a file was written.
    bool on_present(ID3D12Device* device, ID3D12CommandQueue* queue) {
        if (m_phase == 0) { return false; }
        std::scoped_lock _{m_mutex};
        if (m_phase == 1) {
            const D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, STEPS, 0};
            if (FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&m_heap)))) { m_phase = 0; return false; }
            m_steps.clear(); m_steps.reserve(STEPS); m_lists.clear(); m_closed.clear(); m_events.clear(); m_serial = 0;
            if (queue != nullptr) { watch(queue); queue->GetClockCalibration(&m_gpu_clock, &m_cpu_clock); }
        }
        if (m_phase == 1) { m_active.store(true, std::memory_order_release); }
        if (m_phase == 1 + m_frames) { m_active.store(false, std::memory_order_release); unwatch(); }
        if (m_phase++ < 1 + m_frames + SETTLE) { return false; }
        const bool written = write(device);
        m_phase = 0;
        m_heap.Reset();
        return written;
    }

private:
    struct Event { char kind{}; int64_t from{}, to{}; const void* queue{}; uint64_t value{}; std::vector<uint32_t> lists{}; };
    static int64_t now() { LARGE_INTEGER t{}; QueryPerformanceCounter(&t); return t.QuadPart; }
    static bool put(void** slot, void* value) {
        DWORD old{};
        if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) { return false; }
        InterlockedExchangePointer(slot, value);
        VirtualProtect(slot, sizeof(void*), old, &old);
        return true;
    }
    static constexpr std::array<size_t, 4> QUEUE_SLOTS{8, 10, 14, 15}; // UpdateTileMappings, ExecuteCommandLists, Signal, Wait.
    void watch(ID3D12CommandQueue* queue) {
        void* const detours[]{(void*)&on_tiles, (void*)&on_execute, (void*)&on_signal, (void*)&on_wait};
        m_table = *(void***)queue;
        for (size_t i = 0; i < 4; ++i) { m_original[i] = m_table[QUEUE_SLOTS[i]]; }
        for (size_t i = 0; i < 4; ++i) { put(&m_table[QUEUE_SLOTS[i]], detours[i]); }
    }
    void unwatch() { // The originals stay known: a call may still be on its way through.
        if (m_table == nullptr) { return; }
        for (size_t i = 0; i < 4; ++i) { put(&m_table[QUEUE_SLOTS[i]], m_original[i]); }
        m_table = nullptr;
    }
    void note(Event e) { if (active()) { std::scoped_lock _{m_mutex}; m_events.push_back(std::move(e)); } }
    static void WINAPI on_tiles(ID3D12CommandQueue* q, ID3D12Resource* r, UINT n, const D3D12_TILED_RESOURCE_COORDINATE* c, const D3D12_TILE_REGION_SIZE* z, ID3D12Heap* h,
        UINT m, const D3D12_TILE_RANGE_FLAGS* f, const UINT* o, const UINT* t, D3D12_TILE_MAPPING_FLAGS g) {
        const auto from = now();
        ((decltype(&on_tiles))get().m_original[0])(q, r, n, c, z, h, m, f, o, t, g);
        get().note({'T', from, now(), q, n});
    }
    static void WINAPI on_execute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
        Event e{'X', now(), 0, q, n};
        if (get().active()) {
            std::scoped_lock _{get().m_mutex};
            for (UINT i = 0; i < n; ++i) { const auto it = get().m_closed.find((ID3D12GraphicsCommandList*)lists[i]); e.lists.push_back(it != get().m_closed.end() ? it->second : 0); }
        }
        ((decltype(&on_execute))get().m_original[1])(q, n, lists);
        e.to = now();
        get().note(std::move(e));
    }
    static HRESULT WINAPI on_signal(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v) {
        const auto from = now();
        const auto r = ((decltype(&on_signal))get().m_original[2])(q, f, v);
        get().note({'S', from, now(), q, uint64_t(uintptr_t(f)) ^ (v << 48)});
        return r;
    }
    static HRESULT WINAPI on_wait(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v) {
        const auto from = now();
        const auto r = ((decltype(&on_wait))get().m_original[3])(q, f, v);
        get().note({'W', from, now(), q, uint64_t(uintptr_t(f)) ^ (v << 48)});
        return r;
    }

    struct ListState { ID3D12PipelineState* pipeline{}; uint32_t x{}, y{}, w{}, targets{}, serial{}; bool drawing{}, used{}; };
    struct Step { uint32_t list{}; Kind kind{}; uint8_t type{}; ID3D12PipelineState* pipeline{}; uint32_t x{}, y{}, z{}, targets{}; };

    bool write(ID3D12Device* device) {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D12CommandQueue> queue{}; ComPtr<ID3D12CommandAllocator> allocator{}; ComPtr<ID3D12GraphicsCommandList> list{};
        ComPtr<ID3D12Resource> back{}; ComPtr<ID3D12Fence> fence{};
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, STEPS * 8ull, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        if (m_steps.empty() || FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) || FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back)))) { return false; }
        list->ResolveQueryData(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, UINT(m_steps.size()), back.Get(), 0);
        list->Close();
        ID3D12CommandList* const lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), 1);
        for (int i = 0; i < 2000 && fence->GetCompletedValue() < 1; ++i) { Sleep(1); }
        UINT64 frequency{};
        const uint64_t* ticks{};
        if (fence->GetCompletedValue() < 1 || FAILED(queue->GetTimestampFrequency(&frequency)) || FAILED(back->Map(0, nullptr, (void**)&ticks))) { return false; }
        FILE* out{};
        if (_wfopen_s(&out, m_file.c_str(), L"w") != 0) { return false; }
        std::fprintf(out, "%llu %u\n", (unsigned long long)frequency, m_frames);
        for (size_t i = 0; i < m_steps.size(); ++i) {
            const auto& s = m_steps[i];
            std::fprintf(out, "%u %u %u %llx %u %u %u %u %llu\n", s.list, unsigned(s.kind), unsigned(s.type), (unsigned long long)(uintptr_t)s.pipeline, s.x, s.y, s.z, s.targets, (unsigned long long)ticks[i]);
        }
        std::fclose(out);
        auto other = m_file;
        other += L".queue";
        if (_wfopen_s(&out, other.c_str(), L"w") == 0) {
            LARGE_INTEGER cpu{};
            QueryPerformanceFrequency(&cpu);
            std::fprintf(out, "%llu %llu %llu %llu\n", (unsigned long long)frequency, (unsigned long long)cpu.QuadPart, (unsigned long long)m_gpu_clock, (unsigned long long)m_cpu_clock);
            for (const auto& e : m_events) {
                std::fprintf(out, "%c %lld %lld %llx %llx", e.kind, (long long)e.from, (long long)e.to, (unsigned long long)(uintptr_t)e.queue, (unsigned long long)e.value);
                for (const auto l : e.lists) { std::fprintf(out, " %u", l); }
                std::fprintf(out, "\n");
            }
            std::fclose(out);
        }
        back->Unmap(0, nullptr);
        return true;
    }

    std::mutex m_mutex{};
    std::atomic<bool> m_active{};
    std::atomic<uint32_t> m_phase{};
    std::filesystem::path m_file{};
    bool m_each_draw{}, m_lists_only{};
    uint32_t m_frames{FRAMES};
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_heap{};
    std::unordered_map<ID3D12GraphicsCommandList*, ListState> m_lists{};
    std::unordered_map<ID3D12GraphicsCommandList*, uint32_t> m_closed{};
    std::vector<Step> m_steps{};
    std::vector<Event> m_events{};
    void** m_table{};
    std::array<void*, 4> m_original{};
    UINT64 m_gpu_clock{}, m_cpu_clock{};
    uint32_t m_serial{};
};
} // namespace uevr::quad_views
