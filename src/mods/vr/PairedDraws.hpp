#pragma once
// Draws one view's meshes into a second view while the first is recorded, so the engine prepares and submits
// them once. For quad views: the inner view has the outer view's eye point and a smaller field of view, so
// everything it can see is already among the outer view's draws.
//
// How a draw is recognised: the pass to be paired binds a copy of the outer view's camera constants in memory that
// belongs to this class. While that is bound, with the pass's kind of render targets and the outer view's viewport,
// each draw reaches the inner view too, with the inner view's camera, viewport and scissor: in the same call when the
// pipeline has a two-view twin (PipelineTwins.hpp), else in a second one. The inner view's own camera, not a
// magnified viewport, because the main pass tests for exactly equal depth.
//
// Where the left eye's draws cover the right eye too, one draw reaches all four views, in two calls of two views each: one
// call for four took the graphics card (RTX 4090) longer.
//
// This file only follows state and issues calls through `Calls`; CommandListHooks.hpp feeds it.
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <vector>

#include "MaterialTwins.hpp"
#include "PipelineTwins.hpp"
#include "UploadMemoryCopy.hpp"

namespace uevr::quad_views {
struct ViewGroup {
    D3D12_GPU_VIRTUAL_ADDRESS camera{};      // The first view's, the others behind it; mark() fills it in.
    UINT count{};                            // Two or four. The engine draws the first one.
    std::array<D3D12_RECT, 4> rects{};       // Each view's own size.
    UINT min_targets{}, max_targets{};          // Colour targets of the pass. It always has a depth target.
    const std::vector<D3D12_RECT>* hidden{};    // What no lens shows, in the depth target: made the nearest thing before the first draw.
    bool by_size{};                             // The two outer views come first, then the inner ones. Set by mark().
    bool materials{};                           // The Nanite materials of this pass run once for all views (MaterialTwins.hpp).
};

class PairedDraws {
public:
    // The unhooked calls of one command list.
    struct Calls {
        void(WINAPI* viewports)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*){};
        void(WINAPI* scissors)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*){};
        void(WINAPI* constants)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS){};
        void(WINAPI* pipeline)(ID3D12GraphicsCommandList*, ID3D12PipelineState*){};
    };

    // The marked copies live here, in an upload buffer of MARKS * MARK_SIZE bytes that is never given back: an address in
    // it can mean nothing else. A copy is reused after MARKS more, at least five frames later.
    // Each holds the views' cameras, CAMERA_STRIDE bytes apart, the one the engine draws first.
    static constexpr uint32_t CAMERA_STRIDE = dxil::CAMERA_STRIDE, MARKS = 32, MARK_SIZE = CAMERA_STRIDE * 4;
    void attach(D3D12_GPU_VIRTUAL_ADDRESS base, void* bytes) { m_base = base; m_bytes = static_cast<uint8_t*>(bytes); }
    std::atomic<bool> pair_by_size{true};
    std::atomic<bool> skip_inner{false}; // Measuring only: leaves the inner views without these draws.
    void set_twins(PipelineTwins* twins, MaterialTwins* materials) { m_twins = twins; m_materials = materials; }
    // Render thread, before the pass is recorded. The address to draw the first view with, or 0.
    D3D12_GPU_VIRTUAL_ADDRESS mark(ViewGroup group, std::array<const void*, 4> cameras, size_t size) {
        if (m_bytes == nullptr || size == 0 || size > CAMERA_STRIDE || (group.count != 2 && group.count != 4)) { return 0; }
        // Views come as outer, inner, outer, inner. The two outer ones go in one call and the two inner ones in the other.
        group.by_size = group.count == 4 && pair_by_size.load(std::memory_order_relaxed);
        if (group.by_size) { std::swap(cameras[1], cameras[2]); std::swap(group.rects[1], group.rects[2]); }
        for (UINT i = 0; i < group.count; ++i) { if (cameras[i] == nullptr) { return 0; } }
        const auto at = m_next++ % MARKS;
        for (UINT i = 0; i < group.count; ++i) { copy_from_upload(m_bytes + size_t(at) * MARK_SIZE + size_t(i) * CAMERA_STRIDE, cameras[i], size); }
        // A material's job looks for each pixel's view among four (DxilMaterialPatch.hpp). Those that are not there have no pixels.
        for (size_t i = group.count; i < 4; ++i) { std::memset(m_bytes + size_t(at) * MARK_SIZE + i * CAMERA_STRIDE + dxil::CAMERA_RECT_ROW * 16, 0, 16); }
        group.camera = m_base + uint64_t(at) * MARK_SIZE;
        m_groups[at] = group;
        return group.camera;
    }
    // Render thread, after mark() and before the pass is recorded: its materials will run once for all views.
    void merge_materials(D3D12_GPU_VIRTUAL_ADDRESS camera) {
        const auto offset = camera - m_base;
        if (m_base != 0 && offset < uint64_t(MARKS) * MARK_SIZE) { m_groups[size_t(offset / MARK_SIZE)].materials = true; }
    }
    uint64_t take_materials() { return take(MATERIALS); }
    uint64_t take_wrong_materials() { return take(WRONG_MATERIALS); } // Jobs without a twin: wrong in all views but the first. Should stay 0.
    // Those of them that took one call for every two views.
    uint64_t take_instanced() { return take(INSTANCED); }
    uint64_t take_paired() { return take(PAIRED); }
    // Draws of a paired pass that could not be repeated: these are missing from the other views. Should stay 0.
    uint64_t take_masked() { return take(MASKED); }
    uint64_t take_skipped() { return take(SKIPPED); }
    uint64_t take_missed() { return take(MISSED); }

    // Everything below runs on whichever thread records `list`.
    static constexpr size_t RECTS_AT_ONCE = 16;
    static constexpr UINT TWO = 16; // TWO + n: views n and n + 1 at once, with the two-view pipeline.
    enum Counted : size_t { PAIRED, INSTANCED, MISSED, MASKED, SKIPPED, MATERIALS, WRONG_MATERIALS, COUNTED };
    struct State {
        ID3D12PipelineState *pipeline{}, *bound{}; // The engine's, and what is really set: they differ only in TWO.
        ID3D12RootSignature* root{};
        uint64_t slots{}; // Root parameters that hold the marked buffer.
        ViewGroup group{};
        D3D12_VIEWPORT viewport{};
        D3D12_RECT scissor{};
        UINT targets{};
        bool depth{}, has_viewport{}, has_scissor{};
        D3D12_CPU_DESCRIPTOR_HANDLE depth_target{};
        D3D12_GPU_VIRTUAL_ADDRESS masked{}; // The group whose hidden area this list has filled.
        // Compute work of its own: only the materials' jobs matter.
        ID3D12RootSignature* job_root{};
        uint64_t job_slots{};
        bool job_materials{}, job_twin{}; // The camera bound for it is one of a merged pass; `bound` is a material's twin.
        UINT setup{}; // Which of the group's views the list is set up for now, or TWO + n.
        // Counted per list, which one thread writes at a time. One count for all threads costs more than the rest of a draw's work here.
        std::array<uint64_t, COUNTED> counts{};
    };

    void on_reset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) {
        if (auto* s = find(list)) {
            State fresh{pipeline, pipeline};
            fresh.counts = s->counts;
            *s = fresh;
        }
    }
    // The pipeline to set instead of `pipeline`.
    ID3D12PipelineState* on_pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) {
        auto* s = find(list);
        if (s == nullptr) { return pipeline; }
        s->pipeline = s->bound = pipeline;
        s->job_twin = false;
        if (s->job_materials && m_materials != nullptr) {
            if (auto* const twin = m_materials->find(pipeline, false)) { s->job_twin = true; return s->bound = twin; }
        }
        if (s->setup >= TWO && s->slots != 0) { if (auto* const twin = twin_of(*s, false)) { s->bound = twin; } }
        return s->bound;
    }
    void on_root(ID3D12GraphicsCommandList* list, const Calls& calls, ID3D12RootSignature* root) {
        auto* s = find(list);
        if (s == nullptr) { return; }
        if (view_of(s->setup) != 0) { to_first(list, calls, *s); }
        if (s->root != root) { s->root = root; s->slots = 0; } // The same signature again keeps what is bound.
    }
    void on_targets(ID3D12GraphicsCommandList* list, const Calls& calls, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
        if (auto* s = find(list)) {
            to_first(list, calls, *s);
            s->targets = count;
            s->depth = depth != nullptr;
            const auto target = depth != nullptr ? *depth : D3D12_CPU_DESCRIPTOR_HANDLE{};
            if (target.ptr != s->depth_target.ptr) { s->depth_target = target; s->masked = 0; }
        }
    }
    void on_viewports(ID3D12GraphicsCommandList* list, const Calls& calls, UINT count, const D3D12_VIEWPORT* v) {
        if (auto* s = find(list)) { to_first(list, calls, *s); if ((s->has_viewport = count == 1 && v != nullptr)) { s->viewport = *v; } }
    }
    void on_scissors(ID3D12GraphicsCommandList* list, const Calls& calls, UINT count, const D3D12_RECT* r) {
        if (auto* s = find(list)) { to_first(list, calls, *s); if ((s->has_scissor = count == 1 && r != nullptr)) { s->scissor = *r; } }
    }
    // The address to bind instead of `address`.
    D3D12_GPU_VIRTUAL_ADDRESS on_constants(ID3D12GraphicsCommandList* list, const Calls& calls, UINT slot, D3D12_GPU_VIRTUAL_ADDRESS address) {
        if (slot >= 64) { return address; }
        const uint64_t bit = 1ull << slot;
        ViewGroup group{};
        const bool marked = lookup(address, group);
        auto* s = find(list);
        if (s == nullptr || (!marked && (s->slots & bit) == 0)) { return address; }
        if (!marked) {
            if (s->slots == bit) { to_first(list, calls, *s); }
            s->slots &= ~bit;
            return address;
        }
        if (s->slots != 0 && s->group.camera != group.camera) { to_first(list, calls, *s); s->slots = 0; }
        if (s->slots == 0) { s->group = group; }
        s->slots |= bit;
        return camera_of(*s, view_of(s->setup));
    }
    void on_job_root(ID3D12GraphicsCommandList* list, ID3D12RootSignature* root) {
        auto* s = find(list);
        if (s != nullptr && s->job_root != root) { s->job_root = root; s->job_slots = 0; s->job_materials = false; }
    }
    void on_job_constants(ID3D12GraphicsCommandList* list, UINT slot, D3D12_GPU_VIRTUAL_ADDRESS address) {
        if (slot >= 64) { return; }
        auto* s = find(list);
        const uint64_t bit = 1ull << slot;
        if (ViewGroup group{}; s != nullptr && lookup(address, group)) {
            s->job_slots |= bit;
            s->job_materials = group.materials;
        } else if (s != nullptr && (s->job_slots & bit) != 0) {
            s->job_slots &= ~bit;
            if (s->job_slots == 0) { s->job_materials = false; }
        }
    }
    // Before an indirect job: a material of a merged pass runs with its twin, everything else with the engine's own pipeline.
    void on_job(ID3D12GraphicsCommandList* list, const Calls& calls) {
        auto* s = find(list);
        if (s == nullptr) { return; }
        if (s->job_materials && m_materials != nullptr) {
            if (!s->job_twin) {
                if (auto* const twin = m_materials->find(s->pipeline, true)) { calls.pipeline(list, s->bound = twin); s->job_twin = true; }
            }
            count(*s, s->job_twin ? MATERIALS : WRONG_MATERIALS);
        } else if (s->job_twin) {
            calls.pipeline(list, s->bound = s->pipeline);
            s->job_twin = false;
        }
    }
    // Calls draw() once, or once per view. `outer_only`: no inner view can see it (InnerSkip.hpp).
    template <class Draw> void on_draw(ID3D12GraphicsCommandList* list, const Calls& calls, Draw&& draw, bool outer_only = false) {
        auto* s = find(list);
        if (s == nullptr) { draw(); return; }
        if (s->slots == 0) { to_first(list, calls, *s); draw(); return; }
        const bool this_pass = s->depth && s->targets >= s->group.min_targets && s->targets <= s->group.max_targets;
        if (!this_pass || !s->has_viewport || !s->has_scissor || !same_place(s->viewport, s->group.rects[0])) {
            if (this_pass) { count(*s, MISSED); }
            to_first(list, calls, *s);
            draw();
            return;
        }
        if (s->group.hidden != nullptr && s->masked != s->group.camera) {
            // Every list of the pass does it, as any of them may be the first to run. A clear changes no state the engine has set,
            // and 1 is the nearest depth: what was drawn there before is gone too.
            s->masked = s->group.camera;
            if (!s->group.hidden->empty()) {
                // NVIDIA's driver ends the whole program when one clear has about a hundred rectangles, so they go a few at a time.
                const auto& rects = *s->group.hidden;
                for (size_t i = 0; i < rects.size(); i += RECTS_AT_ONCE) {
                    list->ClearDepthStencilView(s->depth_target, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, UINT((std::min)(RECTS_AT_ONCE, rects.size() - i)), rects.data() + i);
                }
                count(*s, MASKED);
            }
        }
        const bool skip = s->group.count == 4 && s->group.by_size && (outer_only || skip_inner.load(std::memory_order_relaxed));
        if (skip) { count(*s, SKIPPED); }
        if (auto* const twin = twin_of(*s, true)) {
            // Whichever views are set up go first, so a run of draws changes over once less per draw.
            const UINT first = s->setup == TWO + 2 ? 2 : 0;
            for (UINT i = 0; i < s->group.count; i += 2) {
                if (skip && (first + i) % 4 == 2) { continue; }
                to_two(list, calls, *s, (first + i) % s->group.count, twin);
                draw();
            }
            count(*s, PAIRED);
            count(*s, INSTANCED);
            return;
        }
        if (s->setup >= TWO || (skip && s->setup > 1)) { to_first(list, calls, *s); }
        draw();
        if (skip) {
            to_view(list, calls, *s, s->setup == 0 ? 1 : 0); // The outer views are 0 and 1, and the first draw was one of them: see below.
            draw();
        } else {
            for (UINT i = 1; i < s->group.count; ++i) { to_view(list, calls, *s, (s->setup + 1) % s->group.count); draw(); }
        }
        count(*s, PAIRED);
    }

private:
    struct alignas(64) Slot { std::atomic<ID3D12GraphicsCommandList*> list{}; State state{}; }; // No two lists in one cache line.

    static void count(State& s, Counted what) {
        std::atomic_ref n{s.counts[what]};
        n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    uint64_t take(Counted what) { // Since the last time.
        uint64_t all{};
        for (auto& slot : m_lists) { all += std::atomic_ref{slot.state.counts[what]}.load(std::memory_order_relaxed); }
        return all - m_taken[what].exchange(all, std::memory_order_relaxed);
    }

    bool lookup(D3D12_GPU_VIRTUAL_ADDRESS address, ViewGroup& out) const {
        const uint64_t offset = address - m_base;
        if (m_base == 0 || offset >= uint64_t(MARKS) * MARK_SIZE || offset % MARK_SIZE != 0) { return false; }
        out = m_groups[size_t(offset / MARK_SIZE)];
        return out.camera == address;
    }
    // Kept per list and not per thread: the engine can hand a half recorded list to another thread.
    State* find(ID3D12GraphicsCommandList* list) {
        static thread_local struct { PairedDraws* owner; ID3D12GraphicsCommandList* list; State* state; } last{};
        if (last.owner == this && last.list == list) { return last.state; }
        const size_t n = m_lists.size();
        for (size_t i = 0, at = size_t(uint64_t(uintptr_t(list)) * 0x9E3779B97F4A7C15ull >> 40) % n; i < n; ++i, at = (at + 1) % n) {
            auto* seen = m_lists[at].list.load(std::memory_order_acquire);
            if (seen == list || (seen == nullptr && (m_lists[at].list.compare_exchange_strong(seen, list) || seen == list))) {
                last = {this, list, &m_lists[at].state};
                return last.state;
            }
        }
        return nullptr;
    }
    static bool same_place(const D3D12_VIEWPORT& v, const D3D12_RECT& r) {
        const auto close = [](float a, LONG b) { return std::fabs(a - float(b)) < 0.5f; };
        return close(v.TopLeftX, r.left) && close(v.TopLeftY, r.top) && close(v.Width, r.right - r.left) && close(v.Height, r.bottom - r.top);
    }
    static void bind(ID3D12GraphicsCommandList* list, const Calls& calls, uint64_t slots, D3D12_GPU_VIRTUAL_ADDRESS address) {
        for (; slots != 0; slots &= slots - 1) { calls.constants(list, UINT(std::countr_zero(slots)), address); }
    }
    ID3D12PipelineState* twin_of(const State& s, bool ask) { return m_twins != nullptr ? m_twins->find(s.pipeline, s.root, ask) : nullptr; }
    static UINT view_of(UINT setup) { return setup >= TWO ? setup - TWO : setup; }
    static D3D12_GPU_VIRTUAL_ADDRESS camera_of(const State& s, UINT view) { return s.group.camera + uint64_t(view) * CAMERA_STRIDE; }
    static void place_of(const State& s, UINT view, D3D12_VIEWPORT& v, D3D12_RECT& r) {
        const auto &from = s.group.rects[0], &to = s.group.rects[view];
        // on_draw() has seen that the viewport is the whole first view.
        v = {float(to.left), float(to.top), float(to.right - to.left), float(to.bottom - to.top), s.viewport.MinDepth, s.viewport.MaxDepth};
        // Cut to the first view before that: without a scissor of its own the engine sets a huge one. A part of it is widened to whole pixels.
        const auto scale = [](LONG at, LONG from_low, LONG from_high, LONG to_low, LONG to_high, bool up) {
            const int64_t size = from_high - from_low, moved = (int64_t(at) - from_low) * (to_high - to_low);
            return to_low + LONG((moved + (up ? size - 1 : 0)) / size);
        };
        const D3D12_RECT part{std::clamp(s.scissor.left, from.left, from.right), std::clamp(s.scissor.top, from.top, from.bottom),
            std::clamp(s.scissor.right, from.left, from.right), std::clamp(s.scissor.bottom, from.top, from.bottom)};
        r = {scale(part.left, from.left, from.right, to.left, to.right, false), scale(part.top, from.top, from.bottom, to.top, to.bottom, false),
            scale(part.right, from.left, from.right, to.left, to.right, true), scale(part.bottom, from.top, from.bottom, to.top, to.bottom, true)};
    }
    static void to_view(ID3D12GraphicsCommandList* list, const Calls& calls, State& s, UINT view) {
        if (view == 0) { to_first(list, calls, s); return; }
        D3D12_VIEWPORT v{};
        D3D12_RECT r{};
        place_of(s, view, v, r);
        calls.viewports(list, 1, &v);
        calls.scissors(list, 1, &r);
        bind(list, calls, s.slots, camera_of(s, view));
        s.setup = view;
    }
    static void to_two(ID3D12GraphicsCommandList* list, const Calls& calls, State& s, UINT first, ID3D12PipelineState* twin) {
        if (s.setup != TWO + first) {
            D3D12_VIEWPORT v[2]{s.viewport};
            D3D12_RECT r[2]{s.scissor};
            for (UINT i = first == 0 ? 1 : 0; i < 2; ++i) { place_of(s, first + i, v[i], r[i]); }
            calls.viewports(list, 2, v);
            calls.scissors(list, 2, r);
            if (view_of(s.setup) != first) { bind(list, calls, s.slots, camera_of(s, first)); }
            s.setup = TWO + first;
        }
        if (s.bound != twin) { calls.pipeline(list, s.bound = twin); }
    }
    static void to_first(ID3D12GraphicsCommandList* list, const Calls& calls, State& s) {
        if (s.setup == 0) { return; }
        calls.viewports(list, 1, &s.viewport);
        calls.scissors(list, 1, &s.scissor);
        if (view_of(s.setup) != 0) { bind(list, calls, s.slots, s.group.camera); }
        if (s.bound != s.pipeline) { calls.pipeline(list, s.bound = s.pipeline); }
        s.setup = 0;
    }

    D3D12_GPU_VIRTUAL_ADDRESS m_base{};
    uint8_t* m_bytes{};
    PipelineTwins* m_twins{};
    MaterialTwins* m_materials{};
    std::array<std::atomic<uint64_t>, COUNTED> m_taken{};
    uint32_t m_next{};
    std::array<ViewGroup, MARKS> m_groups{};
    std::array<Slot, 509> m_lists{};
};
} // namespace uevr::quad_views
