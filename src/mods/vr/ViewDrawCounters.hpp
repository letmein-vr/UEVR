#pragma once
// Counts the draw calls the game records into each viewport, to see what every extra view costs before and
// after single-pass drawing. CommandListHooks.hpp feeds it.
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace uevr::quad_views {
class ViewDrawCounters {
public:
    struct View { int32_t x{}, y{}, w{}, h{}; uint64_t draws{}, indirect{}, mesh{}; uint64_t total() const { return draws + indirect + mesh; } };
    struct Report { uint32_t frames{}; std::vector<View> views{}; uint64_t unassigned{}; }; // Sums over all frames, busiest view first.

    void set_enabled(bool on) { if (m_enabled.exchange(on) != on) { take(); } }
    bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }
    uint32_t end_frame() { return ++m_frames; }

    Report take() { // Reads and clears.
        Report out{m_frames.exchange(0)};
        for (auto& c : m_views) {
            View v{};
            const auto key = c.key.load(std::memory_order_acquire);
            v.draws = c.count[0].exchange(0); v.indirect = c.count[1].exchange(0); v.mesh = c.count[2].exchange(0);
            if (v.total() == 0) { continue; }
            if (&c == &m_views.back()) { out.unassigned = v.total(); continue; }
            v.x = int16_t(key >> 48); v.y = int16_t(key >> 32); v.w = int32_t(key >> 16 & 0xFFFF); v.h = int32_t(key & 0xFFFF);
            out.views.push_back(v);
        }
        std::sort(out.views.begin(), out.views.end(), [](const View& a, const View& b) { return a.total() > b.total(); });
        return out;
    }

    enum Kind { DRAW, INDIRECT, MESH };
    void on_viewports(void* list, UINT n, const D3D12_VIEWPORT* v) {
        if (enabled()) { bound() = {list, n != 0 && v != nullptr ? find(v[0]) : nullptr}; }
    }
    void count(void* list, Kind kind) {
        if (!enabled()) { return; }
        const auto& b = bound();
        auto* view = b.list == list && b.view != nullptr ? b.view : &m_views.back();
        view->count[kind].fetch_add(1, std::memory_order_relaxed);
    }

private:
    struct Counter { std::atomic<uint64_t> key{}; std::array<std::atomic<uint64_t>, 3> count{}; };

    // A list is recorded by one thread at a time, so what this thread last set on it is what is bound.
    struct Bound { void* list{}; Counter* view{}; };
    static Bound& bound() { static thread_local Bound b{}; return b; }
    Counter* find(const D3D12_VIEWPORT& v) {
        const auto part = [](float f) { return uint64_t(uint16_t(std::lround(f))); };
        const auto key = part(v.TopLeftX) << 48 | part(v.TopLeftY) << 32 | part(v.Width) << 16 | part(v.Height);
        if (key == 0) { return &m_views.back(); }
        const size_t n = m_views.size() - 1;
        for (size_t i = 0, at = size_t(key * 0x9E3779B97F4A7C15ull >> 40) % n; i < n; ++i, at = (at + 1) % n) {
            uint64_t seen = m_views[at].key.load(std::memory_order_acquire);
            if (seen == key || (seen == 0 && (m_views[at].key.compare_exchange_strong(seen, key) || seen == key))) { return &m_views[at]; }
        }
        return &m_views.back();
    }

    std::atomic<bool> m_enabled{};
    std::atomic<uint32_t> m_frames{};
    std::array<Counter, 257> m_views{}; // The last one: no viewport known, or no room.
};
} // namespace uevr::quad_views
