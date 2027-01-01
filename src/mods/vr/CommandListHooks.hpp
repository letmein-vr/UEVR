#pragma once
// The command list calls quad views follow, hooked in Direct3D's own function tables: draws are counted per view
// (ViewDrawCounters.hpp) and, in the passes connected to single-pass drawing, repeated for the inner view
// (PairedDraws.hpp). Nothing is hooked until install(); after that, everything passes straight through while unused.
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <mutex>

#include "DeliveryGuard.hpp"
#include "GpuProfiler.hpp"
#include "InnerSkip.hpp"
#include "PairedDraws.hpp"
#include "QuadAfwWarp.hpp"
#include "ViewDrawCounters.hpp"

namespace uevr::quad_views {
class CommandListHooks {
public:
    // Never destroyed: its threads are gone by then. Asked several times for each draw, hence without the check a local static has.
    static __forceinline CommandListHooks& get() {
        auto* const made = s_made.load(std::memory_order_acquire);
        return made != nullptr ? *made : make();
    }
    ViewDrawCounters& counters() { return m_counters; }
    PairedDraws& paired() { return m_paired; }
    PipelineTwins& twins() { return m_twins; }
    MaterialTwins& materials() { return m_materials; }

    // With OFXR-Bridge. NVIDIA's driver does a list that only copies on the card's copy engine ("Present Promoted") once that list was ever
    // handed to the queue DLSS-G's pacer presents from, which is the one UEVR and the bridge work on. Handed to a queue without a way to that
    // engine it reads a null pointer inside ExecuteCommandLists: picture and window froze as generating began (2026-12-29, driver function
    // +797b40, repeated in a small program). A view instance mask as the last thing in a list ends the promotion and does nothing else.
    void keep_lists_off_copy_engine() { m_no_promotion = true; }
    uint64_t kept_off() const { return m_kept_off.load(std::memory_order_relaxed); }

    // The engine's command signatures that draw. ExecuteIndirect also runs compute work, which must never be repeated and
    // which nothing else tells apart: the draw state of the pass before it is still set.
    void set_draw_signatures(const std::array<ID3D12CommandSignature*, 3>& signatures) {
        for (size_t i = 0; i < signatures.size(); ++i) { m_draw_signatures[i].store(signatures[i], std::memory_order_release); }
    }

    bool install(ID3D12Device* device) {
        std::scoped_lock _{m_mutex};
        if (m_tables.load() != 0) { return true; }
        if (device == nullptr) { return false; }
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        m_has_mask = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) && options.ViewInstancingTier != D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(PairedDraws::MARKS) * PairedDraws::MARK_SIZE, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        void* bytes{};
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_marks))) ||
            FAILED(m_marks->Map(0, nullptr, &bytes))) { return false; }
        m_paired.attach(m_marks->GetGPUVirtualAddress(), bytes);
        m_paired.set_twins(&m_twins, &m_materials);
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator{};
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list{};
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) { return false; }
        list->Close();
        // Newest first: only that table is known to reach DispatchMesh.
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList6> list6{};
        if (SUCCEEDED(list.As(&list6))) { add(list6.Get(), true); }
        const IID ids[]{__uuidof(ID3D12GraphicsCommandList5), __uuidof(ID3D12GraphicsCommandList4), __uuidof(ID3D12GraphicsCommandList3),
            __uuidof(ID3D12GraphicsCommandList2), __uuidof(ID3D12GraphicsCommandList1), __uuidof(ID3D12GraphicsCommandList)};
        for (const auto& id : ids) {
            Microsoft::WRL::ComPtr<IUnknown> other{};
            if (SUCCEEDED(list->QueryInterface(id, (void**)other.GetAddressOf()))) { add(other.Get(), false); }
        }
        // The compute queue's lists have a table of their own, which only the stopwatch of test runs needs.
        if (GetEnvironmentVariableW(L"UEVR_TEST_DIR", nullptr, 0) != 0 && GetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", nullptr, 0) == 0) { // With OFXR-Bridge the test game runs what players run.
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> other_allocator{};
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> other{};
            if (SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&other_allocator))) &&
                SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, other_allocator.Get(), nullptr, IID_PPV_ARGS(&other)))) {
                other->Close();
                add(other.Get(), true);
            }
        }
        return m_tables.load() != 0;
    }
    bool complete() const { return m_tables.load() != 0 && !m_failed.load(); }
    void uninstall() { // Only while nothing records.
        std::scoped_lock _{m_mutex};
        m_counters.set_enabled(false);
        m_paired.attach(0, nullptr);
        m_twins.stop();
        m_marks.Reset();
        set_draw_signatures({});
        for (uint32_t t = 0; t < m_tables.load(); ++t) {
            for (size_t i = 0; i < COUNT; ++i) {
                auto& hook = m_hooks[t];
                if (hook.original[i] != nullptr && hook.table[SLOTS[i]] == detour(i)) { write(&hook.table[SLOTS[i]], hook.original[i]); }
            }
        }
        m_tables = 0;
        m_failed = false;
    }

private:
    static __declspec(noinline) CommandListHooks& make() {
        static auto* const instance = new CommandListHooks{};
        s_made.store(instance, std::memory_order_release);
        return *instance;
    }
    static inline std::atomic<CommandListHooks*> s_made{};
    enum Call : size_t { RESET, DRAW, DRAW_INDEXED, VIEWPORTS, SCISSORS, ROOT, CONSTANTS, TARGETS, PIPELINE, CLOSE, DISPATCH, INDIRECT, JOB_ROOT, JOB_CONSTANTS, BARRIER, MESH, COUNT };
    static constexpr std::array<size_t, COUNT> SLOTS{10, 12, 13, 21, 22, 30, 38, 46, 25, 9, 14, 59, 29, 37, 26, 79};
    struct Hook { void** table{}; std::array<void*, COUNT> original{}; };
    using List = ID3D12GraphicsCommandList;

    static void* detour(size_t i) {
        void* const all[COUNT]{(void*)&reset, (void*)&draw, (void*)&draw_indexed, (void*)&viewports, (void*)&scissors, (void*)&root,
            (void*)&constants, (void*)&targets, (void*)&pipeline, (void*)&close, (void*)&dispatch, (void*)&execute_indirect, (void*)&job_root, (void*)&job_constants, (void*)&barrier, (void*)&dispatch_mesh};
        return all[i];
    }
    static bool write(void** slot, void* value) {
        DWORD old{};
        if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) { return false; }
        InterlockedExchangePointer(slot, value);
        VirtualProtect(slot, sizeof(void*), old, &old);
        return true;
    }
    void add(IUnknown* list, bool has_mesh) {
        auto** table = *(void***)list;
        const auto n = m_tables.load();
        for (uint32_t t = 0; t < n; ++t) { if (m_hooks[t].table == table) { return; } }
        if (n == m_hooks.size()) { m_failed = true; return; }
        auto& hook = m_hooks[n];
        hook = {table};
        const size_t count = has_mesh ? size_t(COUNT) : size_t(MESH);
        for (size_t i = 0; i < count; ++i) { hook.original[i] = table[SLOTS[i]]; }
        m_tables.store(n + 1, std::memory_order_release); // The originals must be there before the first call arrives.
        for (size_t i = 0; i < count; ++i) { if (!write(&table[SLOTS[i]], detour(i))) { m_failed = true; } }
    }
    // The game's velocity for UEVR's own frame warp, as soon as it is drawn.
    static void STDMETHODCALLTYPE barrier(List* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
        const auto original = (VelocityTap::Barrier)hook_of(list).original[BARRIER];
        original(list, count, barriers);
        if (auto& tap = VelocityTap::get(); tap.wanted() && barriers != nullptr) { tap.on_barrier(list, count, barriers, original); }
    }
    static const Hook& hook_of(void* list) {
        auto& self = get();
        auto** table = *(void***)list;
        for (auto& hook : self.m_hooks) { if (hook.table == table) { return hook; } }
        return self.m_hooks[0];
    }
    static PairedDraws::Calls calls(const Hook& h) {
        return {(decltype(PairedDraws::Calls::viewports))h.original[VIEWPORTS], (decltype(PairedDraws::Calls::scissors))h.original[SCISSORS],
            (decltype(PairedDraws::Calls::constants))h.original[CONSTANTS], (decltype(PairedDraws::Calls::pipeline))h.original[PIPELINE]};
    }
    template <class Draw> static void any_draw(List* list, const Hook& h, ViewDrawCounters::Kind kind, Draw&& draw, bool outer_only = false) {
        auto& self = get();
        self.m_counters.count(list, kind);
        GpuProfiler::get().step(list, GpuProfiler::DRAWS);
        self.m_paired.on_draw(list, calls(h), draw, outer_only);
    }

    static HRESULT WINAPI reset(List* list, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
        uevr::delivery_guard::Guard::get().on_list_reset(list, a);
        get().m_paired.on_reset(list, p);
        const auto result = ((decltype(&reset))hook_of(list).original[RESET])(list, a, p);
        if (SUCCEEDED(result)) { GpuProfiler::get().on_reset(list, p); }
        return result;
    }
    static HRESULT WINAPI close(List* list) {
        GpuProfiler::get().step(list, GpuProfiler::END);
        if (auto& self = get(); self.m_no_promotion.load(std::memory_order_relaxed) && self.m_has_mask && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList1> newer{};
            if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&newer)))) { newer->SetViewInstanceMask(1); self.m_kept_off.fetch_add(1, std::memory_order_relaxed); }
        }
        return ((decltype(&close))hook_of(list).original[CLOSE])(list);
    }
    static void WINAPI dispatch(List* list, UINT x, UINT y, UINT z) {
        GpuProfiler::get().step(list, GpuProfiler::DISPATCH, x, y, z);
        ((decltype(&dispatch))hook_of(list).original[DISPATCH])(list, x, y, z);
    }
    static void WINAPI pipeline(List* list, ID3D12PipelineState* p) {
        GpuProfiler::get().on_pipeline(list, p);
        p = get().m_paired.on_pipeline(list, p);
        ((decltype(&pipeline))hook_of(list).original[PIPELINE])(list, p);
    }
    static void WINAPI viewports(List* list, UINT n, const D3D12_VIEWPORT* v) {
        const auto& h = hook_of(list);
        get().m_counters.on_viewports(list, n, v);
        GpuProfiler::get().on_viewport(list, n, v);
        get().m_paired.on_viewports(list, calls(h), n, v);
        ((decltype(&viewports))h.original[VIEWPORTS])(list, n, v);
    }
    static void WINAPI scissors(List* list, UINT n, const D3D12_RECT* r) {
        const auto& h = hook_of(list);
        get().m_paired.on_scissors(list, calls(h), n, r);
        ((decltype(&scissors))h.original[SCISSORS])(list, n, r);
    }
    static void WINAPI root(List* list, ID3D12RootSignature* r) {
        const auto& h = hook_of(list);
        get().m_paired.on_root(list, calls(h), r);
        ((decltype(&root))h.original[ROOT])(list, r);
    }
    static void WINAPI constants(List* list, UINT slot, D3D12_GPU_VIRTUAL_ADDRESS address) {
        const auto& h = hook_of(list);
        address = get().m_paired.on_constants(list, calls(h), slot, address);
        ((decltype(&constants))h.original[CONSTANTS])(list, slot, address);
    }
    static void WINAPI job_root(List* list, ID3D12RootSignature* r) {
        get().m_paired.on_job_root(list, r);
        ((decltype(&job_root))hook_of(list).original[JOB_ROOT])(list, r);
    }
    static void WINAPI job_constants(List* list, UINT slot, D3D12_GPU_VIRTUAL_ADDRESS address) {
        get().m_paired.on_job_constants(list, slot, address);
        ((decltype(&job_constants))hook_of(list).original[JOB_CONSTANTS])(list, slot, address);
    }
    static void WINAPI targets(List* list, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, BOOL range, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
        const auto& h = hook_of(list);
        get().m_paired.on_targets(list, calls(h), n, ds);
        GpuProfiler::get().on_targets(list, n, ds != nullptr);
        ((decltype(&targets))h.original[TARGETS])(list, n, rt, range, ds);
    }
    static void WINAPI draw(List* list, UINT a, UINT b, UINT c, UINT d) {
        const auto& h = hook_of(list);
        const bool outer_only = draw_mark::take_off_count(b);
        any_draw(list, h, ViewDrawCounters::DRAW, [&] { ((decltype(&draw))h.original[DRAW])(list, a, b, c, d); }, outer_only);
    }
    static void WINAPI draw_indexed(List* list, UINT a, UINT b, UINT c, INT d, UINT e) {
        const auto& h = hook_of(list);
        const bool outer_only = draw_mark::take_off_count(b);
        any_draw(list, h, ViewDrawCounters::DRAW, [&] { ((decltype(&draw_indexed))h.original[DRAW_INDEXED])(list, a, b, c, d, e); }, outer_only);
    }
    static void WINAPI execute_indirect(List* list, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co) {
        const auto& h = hook_of(list);
        const auto run = [&] { ((decltype(&execute_indirect))h.original[INDIRECT])(list, s, n, a, ao, c, co); };
        auto& self = get();
        bool draws{};
        for (const auto& known : self.m_draw_signatures) { draws |= s != nullptr && known.load(std::memory_order_acquire) == s; }
        if (draws) {
            const bool outer_only = draw_mark::take_off_offset(ao);
            any_draw(list, h, ViewDrawCounters::INDIRECT, run, outer_only);
            return;
        }
        self.m_counters.count(list, ViewDrawCounters::INDIRECT);
        self.m_paired.on_job(list, calls(h));
        GpuProfiler::get().step(list, GpuProfiler::DISPATCH_INDIRECT, uint32_t(ao));
        run();
    }
    static void WINAPI dispatch_mesh(List* list, UINT x, UINT y, UINT z) {
        const auto& h = hook_of(list);
        any_draw(list, h, ViewDrawCounters::MESH, [&] { ((decltype(&dispatch_mesh))h.original[MESH])(list, x, y, z); });
    }

    std::mutex m_mutex{};
    std::atomic<uint32_t> m_tables{};
    std::atomic<bool> m_failed{};
    std::atomic<bool> m_no_promotion{}, m_has_mask{};
    std::atomic<uint64_t> m_kept_off{};
    std::array<Hook, 8> m_hooks{};
    std::array<std::atomic<ID3D12CommandSignature*>, 3> m_draw_signatures{};
    Microsoft::WRL::ComPtr<ID3D12Resource> m_marks{};
    ViewDrawCounters m_counters{};
    PipelineTwins m_twins{};
    MaterialTwins m_materials{};
    PairedDraws m_paired{};
};
} // namespace uevr::quad_views
