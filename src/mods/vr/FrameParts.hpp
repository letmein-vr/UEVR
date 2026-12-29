#pragma once
// Where a frame's time goes between the game, render and presenting threads. Every ten seconds one line with the middle and the
// slowest tenth of each part. fpsVR's "CPU" spans from the head position to the finished picture, waits included; this takes it apart.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

namespace uevr::quad_views {
class FrameParts {
public:
    static FrameParts& get() { static auto* const one = new FrameParts{}; return *one; }

    void tick() { // Game thread: a new frame begins.
        const auto at = now();
        std::scoped_lock _{m_mutex};
        if (m_tick != 0) { add(TICK_TO_TICK, at - m_tick); }
        if (m_out != 0) { add(OUT_TO_TICK, at - m_out); }
        m_tick = at;
    }
    void cameras(uint32_t frame) { // Game thread: the frame's views are made.
        const auto at = now();
        std::scoped_lock _{m_mutex};
        auto& f = m_frames[frame % m_frames.size()];
        if (f.number == frame && f.tick != 0) { return; }
        f = {frame, m_tick, at, 0};
        if (m_tick != 0) { add(TICK_TO_CAMERAS, at - m_tick); }
    }
    void render(uint32_t frame) { // Render thread: begins with it.
        const auto at = now();
        std::scoped_lock _{m_mutex};
        auto& f = m_frames[frame % m_frames.size()];
        if (f.number != frame || f.render != 0) { return; }
        f.render = at;
        add(CAMERAS_TO_RENDER, at - f.cameras);
    }
    void present_in(uint32_t frame) { // Presenting thread.
        const auto at = now();
        std::scoped_lock _{m_mutex};
        m_presenting = frame;
        m_in = at;
        if (m_out != 0) { add(OUT_TO_IN, at - m_out); }
        if (const auto& f = m_frames[frame % m_frames.size()]; f.number == frame && f.render != 0) { add(RENDER_TO_IN, at - f.render); }
    }
    void waited(int64_t ns) { std::scoped_lock _{m_mutex}; add(WAIT, ns); }
    void ended(int64_t ns) { std::scoped_lock _{m_mutex}; add(END, ns); }
    void present_out(int state) { // The picture is with the headset's software.
        const auto at = now();
        std::string text{};
        {
            std::scoped_lock _{m_mutex};
            m_out = at;
            if (m_in != 0) { add(IN_TO_OUT, at - m_in); }
            if (const auto& f = m_frames[m_presenting % m_frames.size()]; f.number == m_presenting && f.tick != 0) {
                add(TICK_TO_OUT, at - f.tick);
                add(CAMERAS_TO_OUT, at - f.cameras);
            }
            if (state != m_state) { clear(at); m_state = state; }
            if (at - m_begun < 10'000'000'000) { return; }
            text = report();
            clear(at);
        }
        spdlog::info("[FrameParts] {}: {}", state == 0 ? "Quad views off" : state == 1 ? "Quad views, no frame warp" : "Quad views with frame warp", text);
    }

    static int64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

private:
    enum Part : size_t { TICK_TO_TICK, TICK_TO_CAMERAS, CAMERAS_TO_RENDER, RENDER_TO_IN, OUT_TO_IN, IN_TO_OUT, END, WAIT, OUT_TO_TICK, TICK_TO_OUT, CAMERAS_TO_OUT, PARTS };
    static constexpr std::array<const char*, PARTS> NAMES{"game frame to game frame", "game start to cameras", "cameras to render start", "render start to present", "driver thread between presents",
        "present, all of it", "of it xrEndFrame", "of it xrWaitFrame", "last present done to game start", "game start to present done", "cameras to present done"};
    struct Frame { uint32_t number{}; int64_t tick{}, cameras{}, render{}; };

    void add(Part part, int64_t ns) { if (ns >= 0 && ns < 200'000'000 && m_parts[part].size() < 4000) { m_parts[part].push_back(float(double(ns) / 1e6)); } }
    void clear(int64_t at) { for (auto& p : m_parts) { p.clear(); } m_begun = at; }
    std::string report() {
        std::string out{};
        for (size_t i = 0; i < PARTS; ++i) {
            auto& p = m_parts[i];
            if (p.empty()) { continue; }
            std::sort(p.begin(), p.end());
            out += fmt::format("{}{} {:.1f}/{:.1f}", out.empty() ? "" : "; ", NAMES[i], p[p.size() / 2], p[p.size() * 9 / 10]);
        }
        return out + " ms (middle/slowest tenth)";
    }

    std::mutex m_mutex{};
    std::array<Frame, 16> m_frames{};
    std::array<std::vector<float>, PARTS> m_parts{};
    int64_t m_tick{}, m_in{}, m_out{}, m_begun{};
    uint32_t m_presenting{};
    int m_state{-1};
};
} // namespace uevr::quad_views
