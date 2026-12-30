#pragma once
// The way of a frame to the headset, chosen frame by frame: through OFXR-Bridge, or straight to SteamVR past it.
//
// With frame generation off the bridge lets the game begin a frame only once the one before was DELIVERED. The game's 7 ms of driver
// thread and 7 ms of card then come one after the other, which never fits into 11.1 ms, and after the first miss it falls back to a way
// that brought 33 of 98 pictures a second to the headset (2026-12-29). Without the bridge the two overlap. So while nothing is generated,
// the frames go straight to SteamVR, exactly as without the bridge.
//
//  - Every swapchain gets a twin of SteamVR's own. Its images stand behind the bridge's in the same list, so that UEVR sees one swapchain
//    with more images; which half it gets depends on the way.
//    SteamVR allows a program 16 swapchains, the bridge's own among them: what is only used while frames are generated gets no twin (OnlyBridge).
//  - The bridge's own thread goes on asking SteamVR for frames. While the way is straight, those calls are answered here and never reach it.
//    A frame it had really begun is let through to its end first: SteamVR knows only one owner of the frame loop at a time.
//  - The way changes only between two frames of the game.
#include <windows.h>

#include <openxr/openxr.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace uevr::headset_path {
struct Calls {
    PFN_xrCreateSwapchain create{};
    PFN_xrDestroySwapchain destroy{};
    PFN_xrEnumerateSwapchainImages images{};
    PFN_xrAcquireSwapchainImage acquire{};
    PFN_xrWaitSwapchainImage wait_image{};
    PFN_xrReleaseSwapchainImage release{};
    // Of the frame loop. Kept as functions: SteamVR's are hooked, and these lead past the hooks.
    std::function<XrResult(XrSession, const XrFrameWaitInfo*, XrFrameState*)> wait{};
    std::function<XrResult(XrSession, const XrFrameBeginInfo*)> begin{};
    std::function<XrResult(XrSession, const XrFrameEndInfo*)> end{};
};

// While one of these lives, the swapchains this thread makes get no twin.
struct OnlyBridge {
    OnlyBridge() { on = true; }
    ~OnlyBridge() { on = false; }
    OnlyBridge(const OnlyBridge&) = delete;
    static inline thread_local bool on{};
};

class Path {
public:
    using Clock = std::chrono::steady_clock;

    // `bridged`: as the loader gives them. `straight`: SteamVR's own. `usable`: the queue SteamVR works on is known.
    // `before_write` / `after_write`: put our writing into an image in order with SteamVR's reading of it, on the card.
    struct Setup {
        Calls bridged{}, straight{};
        std::function<bool()> allowed{}, wanted{}, usable{};
        std::function<void(double waited_ms, double period_ms)> waited{}; // After each wait for a frame, whichever way.
        std::function<void()> before_write{}, after_write{};
        size_t image_size{};
        XrStructureType image_type{};
    };
    void setup(Setup s) {
        std::scoped_lock _{m_mutex};
        m_ = std::move(s);
        m_on = true;
    }
    bool on() const { return m_on; }
    bool straight() const { return m_straight; }
    bool frame_straight() const { return m_frame_straight; }
    bool possible() const { return m_on && !m_broken && m_lacking == 0 && (!m_.allowed || m_.allowed()) && m_.usable(); }
    uint64_t knocks() const { return m_knocks; }

    // ---- What UEVR calls.
    XrResult create(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* out) {
        const auto result = m_.bridged.create(session, info, out);
        if (result != XR_SUCCESS) { spdlog::warn("[HeadsetPath] The bridge made no swapchain of {}x{} ({}); {} made so far, {} of them twice", info->width, info->height, (int)result, m_made.load(), m_chains.size()); return result; }
        ++m_made;
        if (info->createFlags != 0 || OnlyBridge::on) { return result; }
        XrSwapchain twin{XR_NULL_HANDLE};
        const auto second = m_.straight.create(session, info, &twin);
        std::scoped_lock _{m_mutex};
        m_chains[*out] = {XR_FAILED(second) ? XR_NULL_HANDLE : twin};
        if (XR_FAILED(second)) { ++m_lacking; spdlog::warn("[HeadsetPath] SteamVR made no second swapchain of {}x{} ({}), with {} made and {} of them twice: while it is in use, all goes through the bridge", info->width, info->height, (int)second, m_made.load(), m_chains.size()); }
        return result;
    }
    XrResult destroy(XrSwapchain chain) {
        XrSwapchain twin{XR_NULL_HANDLE};
        {
            std::scoped_lock _{m_mutex};
            if (const auto it = m_chains.find(chain); it != m_chains.end()) { twin = it->second.twin; m_held -= it->second.held; m_lacking -= twin == XR_NULL_HANDLE; m_chains.erase(it); }
            m_made -= m_made != 0;
        }
        if (twin != XR_NULL_HANDLE) { m_.straight.destroy(twin); }
        return m_.bridged.destroy(chain);
    }
    XrResult images(XrSwapchain chain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* out) {
        const auto twin = twin_of(chain);
        if (twin == XR_NULL_HANDLE) { return m_.bridged.images(chain, capacity, count, out); }
        uint32_t first{}, second{};
        auto result = m_.bridged.images(chain, 0, &first, nullptr);
        if (XR_FAILED(result)) { return result; }
        result = m_.straight.images(twin, 0, &second, nullptr);
        if (XR_FAILED(result)) { return result; }
        *count = first + second;
        if (capacity == 0) { return XR_SUCCESS; }
        if (capacity < first + second) { return XR_ERROR_SIZE_INSUFFICIENT; }
        if (out == nullptr || out->type != m_.image_type) { return XR_ERROR_VALIDATION_FAILURE; }
        result = m_.bridged.images(chain, first, &first, out);
        if (XR_FAILED(result)) { return result; }
        result = m_.straight.images(twin, second, &second, (XrSwapchainImageBaseHeader*)((uint8_t*)out + m_.image_size * first));
        if (XR_FAILED(result)) { return result; }
        std::scoped_lock _{m_mutex};
        m_chains[chain].first = first;
        return XR_SUCCESS;
    }
    XrResult acquire(XrSwapchain chain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
        XrSwapchain twin{};
        uint32_t first{};
        {
            std::scoped_lock _{m_mutex};
            const auto it = m_chains.find(chain);
            if (it != m_chains.end() && it->second.held == 0) { it->second.to_twin = m_frame_straight; }
            if (it != m_chains.end() && it->second.to_twin) { twin = it->second.twin; first = it->second.first; }
        }
        if (twin != XR_NULL_HANDLE) { m_.before_write(); }
        const auto result = twin != XR_NULL_HANDLE ? m_.straight.acquire(twin, info, index) : m_.bridged.acquire(chain, info, index);
        if (XR_FAILED(result)) { return result; }
        *index += first;
        std::scoped_lock _{m_mutex};
        if (const auto it = m_chains.find(chain); it != m_chains.end()) { ++it->second.held; ++m_held; }
        return result;
    }
    XrResult wait_image(XrSwapchain chain, const XrSwapchainImageWaitInfo* info) {
        const auto twin = held_twin_of(chain);
        return twin != XR_NULL_HANDLE ? m_.straight.wait_image(twin, info) : m_.bridged.wait_image(chain, info);
    }
    XrResult release(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
        const auto twin = held_twin_of(chain);
        if (twin != XR_NULL_HANDLE) { m_.after_write(); }
        const auto result = twin != XR_NULL_HANDLE ? m_.straight.release(twin, info) : m_.bridged.release(chain, info);
        if (XR_FAILED(result)) { return result; }
        std::scoped_lock _{m_mutex};
        if (const auto it = m_chains.find(chain); it != m_chains.end() && it->second.held != 0) {
            --it->second.held; --m_held;
            if (twin != XR_NULL_HANDLE) { it->second.filled = true; }
        }
        return result;
    }
    XrResult wait_frame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
        choose();
        const bool straight = m_frame_straight;
        const auto from = Clock::now();
        const auto result = straight ? m_.straight.wait(session, info, state) : m_.bridged.wait(session, info, state);
        if (XR_SUCCEEDED(result) && m_.waited) {
            // The bridge calls two steps one while it generates: the step SteamVR told last counts.
            m_.waited(std::chrono::duration<double, std::milli>(Clock::now() - from).count(), double(std::clamp<int64_t>(m_period, 2'000'000, 50'000'000)) / 1e6);
        }
        std::scoped_lock _{m_mutex};
        if (XR_SUCCEEDED(result)) {
            m_open = true;
            if (straight) { m_time = state->predictedDisplayTime; m_period = state->predictedDisplayPeriod; m_time_at = Clock::now(); }
        }
        return result;
    }
    XrResult begin_frame(XrSession session, const XrFrameBeginInfo* info) {
        return m_frame_straight ? m_.straight.begin(session, info) : m_.bridged.begin(session, info);
    }
    XrResult end_frame(XrSession session, const XrFrameEndInfo* info) {
        const auto result = !m_frame_straight ? m_.bridged.end(session, info) : end_straight(session, info);
        if (XR_SUCCEEDED(result)) { std::scoped_lock _{m_mutex}; m_open = false; }
        if (XR_SUCCEEDED(result) && m_frame_straight) { knock(session); }
        return result;
    }
    // The session ends or is gone: begin anew through the bridge, which has to bring up the next one.
    void session_ended() {
        std::scoped_lock _{m_mutex};
        m_straight = false; m_open = false;
        m_not_before = Clock::now() + std::chrono::seconds(3);
        m_changed.notify_all();
    }

    // The bridge made its queue for that session, and the next one gets another that nobody here knows: the bridge's way from then on.
    void session_gone() {
        std::scoped_lock _{m_mutex};
        m_straight = m_frame_straight = false; m_open = false; m_held = 0;
        m_broken = m_broken || m_on;
        m_chains.clear(); m_made = m_lacking = 0; m_waits.clear(); m_begun = NONE;
        m_changed.notify_all();
    }

    // ---- What the bridge's thread calls of SteamVR. False: go on to SteamVR. True: answered here.
    bool bridge_wait(XrFrameState* state) {
        std::unique_lock lock{m_mutex};
        if (!m_straight) { m_waits.push_back(true); return false; }
        const auto period = std::chrono::nanoseconds(std::clamp<int64_t>(m_period, 2'000'000, 50'000'000));
        const auto due = (std::max)(m_next_answer, Clock::now());
        m_next_answer = due + period;
        // At the headset's rate, or its loop would spin. Let go as soon as the way changes.
        m_changed.wait_until(lock, due + period, [&] { return !m_straight; });
        if (state != nullptr) {
            const auto since = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_time_at).count();
            m_answered = (std::max)(m_answered + 1, m_time + since);
            state->predictedDisplayTime = m_answered; state->predictedDisplayPeriod = period.count(); state->shouldRender = XR_TRUE;
        }
        m_waits.push_back(false);
        return true;
    }
    void bridge_wait_failed() { std::scoped_lock _{m_mutex}; if (!m_waits.empty()) { m_waits.pop_back(); } m_changed.notify_all(); }
    bool bridge_begin() {
        std::scoped_lock _{m_mutex};
        const bool real = m_waits.empty() || m_waits.front();
        if (!m_waits.empty()) { m_waits.pop_front(); }
        m_begun = real ? REAL : ANSWERED;
        m_changed.notify_all();
        return !real;
    }
    bool bridge_end() { if (s_knocking) { return true; } std::scoped_lock _{m_mutex}; if (m_begun != ANSWERED) { return false; } m_begun = NONE; return true; }
    void bridge_ended() { std::scoped_lock _{m_mutex}; m_begun = NONE; m_changed.notify_all(); }

private:
    struct Chain { XrSwapchain twin{}; uint32_t first{}, held{}; bool to_twin{}, filled{}; };
    enum Begun { NONE, REAL, ANSWERED };

    XrSwapchain twin_of(XrSwapchain chain) { std::scoped_lock _{m_mutex}; const auto it = m_chains.find(chain); return it != m_chains.end() ? it->second.twin : XR_NULL_HANDLE; }
    XrSwapchain held_twin_of(XrSwapchain chain) {
        std::scoped_lock _{m_mutex};
        const auto it = m_chains.find(chain);
        return it != m_chains.end() && it->second.held != 0 && it->second.to_twin ? it->second.twin : XR_NULL_HANDLE;
    }
    XrSwapchain filled_twin_of(XrSwapchain chain) {
        std::scoped_lock _{m_mutex};
        const auto it = m_chains.find(chain);
        return it != m_chains.end() && it->second.filled ? it->second.twin : XR_NULL_HANDLE;
    }

    // The bridge says "the game runs" and takes over what is switched in its menu only when the game ends a frame. While none comes by, it gets the
    // end of one that is none, three times a second: it does both and then refuses it. On the thread that ends the frames, as it remembers threads.
    void knock(XrSession session) {
        const auto now = Clock::now();
        if (now < m_next_knock) { return; }
        m_next_knock = now + std::chrono::milliseconds(300);
        XrFrameEndInfo none{};
        none.type = XR_TYPE_UNKNOWN;
        none.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        s_knocking = true; // Should it pass it on all the same, SteamVR does not get to see it.
        const auto result = m_.bridged.end(session, &none);
        s_knocking = false;
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - now).count();
        m_longest_knock = (std::max)(m_longest_knock, ms);
        if (m_knocks++ == 0 || m_knocks % 200 == 0) { spdlog::info("[HeadsetPath] The bridge was told {} times that the game runs; answer {}, longest {:.2f} ms", m_knocks, (int)result, m_longest_knock); }
    }

    // Before a frame of the game: which way it goes.
    void choose() {
        const bool want = possible() && m_.wanted();
        std::unique_lock lock{m_mutex};
        if (m_open || m_held != 0) { m_late += want != m_frame_straight; if (m_late == 100) { spdlog::warn("[HeadsetPath] The way can not change: a frame or an image is always open ({}, {})", m_open, m_held); } return; }
        if (want == m_straight && want == m_frame_straight) { return; }
        const auto now = Clock::now();
        if (want && now < m_not_before) { m_frame_straight = false; return; }
        m_late = 0;
        if (!want) {
            m_straight = m_frame_straight = false;
            m_changed.notify_all();
            spdlog::info("[HeadsetPath] Through the bridge");
            return;
        }
        for (auto& [_, chain] : m_chains) { chain.filled = false; } // What the twins still hold is old.
        m_straight = true;
        const auto real_wait = [&] { return std::find(m_waits.begin(), m_waits.end(), true) != m_waits.end(); };
        if (!m_changed.wait_for(lock, std::chrono::milliseconds(150), [&] { return !real_wait() && m_begun != REAL; })) {
            m_straight = m_frame_straight = false;
            m_not_before = Clock::now() + std::chrono::seconds(2);
            m_changed.notify_all();
            spdlog::warn("[HeadsetPath] The bridge did not finish its frame: tried again in 2 s");
            return;
        }
        m_frame_straight = true;
        spdlog::info("[HeadsetPath] Straight to SteamVR, after {:.1f} ms", std::chrono::duration<double, std::milli>(Clock::now() - now).count());
    }

    XrResult end_straight(XrSession session, const XrFrameEndInfo* info) {
        // The same layers with SteamVR's own swapchains. One whose twin holds nothing yet is left out.
        std::deque<std::vector<XrCompositionLayerProjectionView>> views;
        std::deque<XrCompositionLayerProjection> projections;
        std::deque<XrCompositionLayerDepthInfoKHR> depths;
        std::deque<XrCompositionLayerQuad> quads;
        std::deque<XrCompositionLayerCylinderKHR> cylinders;
        std::vector<const XrCompositionLayerBaseHeader*> layers;
        for (uint32_t i = 0; i < info->layerCount; ++i) {
            const auto* const base = info->layers[i];
            if (base == nullptr) { continue; }
            if (base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                auto layer = *(const XrCompositionLayerProjection*)base;
                std::vector<XrCompositionLayerProjectionView> own(layer.views, layer.views + layer.viewCount);
                bool good = true;
                for (auto& view : own) {
                    view.subImage.swapchain = filled_twin_of(view.subImage.swapchain);
                    good = good && view.subImage.swapchain != XR_NULL_HANDLE;
                    if (const auto* next = (const XrCompositionLayerDepthInfoKHR*)view.next; next != nullptr && next->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) {
                        const auto twin = filled_twin_of(next->subImage.swapchain);
                        view.next = next->next;
                        if (twin != XR_NULL_HANDLE) { depths.push_back(*next); depths.back().subImage.swapchain = twin; view.next = &depths.back(); }
                    }
                }
                if (!good) { continue; }
                views.push_back(std::move(own));
                layer.views = views.back().data();
                projections.push_back(layer);
                layers.push_back((const XrCompositionLayerBaseHeader*)&projections.back());
            } else if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                auto layer = *(const XrCompositionLayerQuad*)base;
                if ((layer.subImage.swapchain = filled_twin_of(layer.subImage.swapchain)) == XR_NULL_HANDLE) { continue; }
                quads.push_back(layer);
                layers.push_back((const XrCompositionLayerBaseHeader*)&quads.back());
            } else if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                auto layer = *(const XrCompositionLayerCylinderKHR*)base;
                if ((layer.subImage.swapchain = filled_twin_of(layer.subImage.swapchain)) == XR_NULL_HANDLE) { continue; }
                cylinders.push_back(layer);
                layers.push_back((const XrCompositionLayerBaseHeader*)&cylinders.back());
            }
        }
        auto own = *info;
        own.layerCount = (uint32_t)layers.size();
        own.layers = layers.empty() ? nullptr : layers.data();
        return m_.straight.end(session, &own);
    }

    Setup m_{};
    std::atomic<bool> m_on{}, m_broken{};
    std::atomic<uint32_t> m_made{}, m_lacking{}; // Swapchains of UEVR; those SteamVR refused a twin for.
    std::mutex m_mutex{};
    std::condition_variable m_changed{};
    std::unordered_map<XrSwapchain, Chain> m_chains{};
    uint32_t m_held{}, m_late{};
    std::atomic<bool> m_straight{};       // The bridge's calls are answered here.
    std::atomic<bool> m_frame_straight{}; // The game's present frame goes straight.
    bool m_open{};                        // The game waited for a frame and has not ended it.
    std::deque<bool> m_waits{};           // The bridge's, not begun yet: true = SteamVR's own.
    Begun m_begun{NONE};
    Clock::time_point m_not_before{}, m_next_answer{}, m_time_at{}, m_next_knock{};
    uint64_t m_knocks{};
    double m_longest_knock{};
    static inline thread_local bool s_knocking{};
    XrTime m_time{}, m_answered{};
    XrDuration m_period{11'111'111};
};

inline Path& path() { static auto* const one = new Path{}; return *one; } // Never destroyed, the bridge's threads outlive us.

inline Calls loader_calls() {
    return {&::xrCreateSwapchain, &::xrDestroySwapchain, &::xrEnumerateSwapchainImages, &::xrAcquireSwapchainImage, &::xrWaitSwapchainImage, &::xrReleaseSwapchainImage, &::xrWaitFrame, &::xrBeginFrame, &::xrEndFrame};
}
inline XrResult create_swapchain(XrSession s, const XrSwapchainCreateInfo* i, XrSwapchain* o) { return path().on() ? path().create(s, i, o) : ::xrCreateSwapchain(s, i, o); }
inline XrResult destroy_swapchain(XrSwapchain c) { return path().on() ? path().destroy(c) : ::xrDestroySwapchain(c); }
inline XrResult swapchain_images(XrSwapchain c, uint32_t n, uint32_t* o, XrSwapchainImageBaseHeader* i) { return path().on() ? path().images(c, n, o, i) : ::xrEnumerateSwapchainImages(c, n, o, i); }
inline XrResult acquire_image(XrSwapchain c, const XrSwapchainImageAcquireInfo* i, uint32_t* o) { return path().on() ? path().acquire(c, i, o) : ::xrAcquireSwapchainImage(c, i, o); }
inline XrResult wait_image(XrSwapchain c, const XrSwapchainImageWaitInfo* i) { return path().on() ? path().wait_image(c, i) : ::xrWaitSwapchainImage(c, i); }
inline XrResult release_image(XrSwapchain c, const XrSwapchainImageReleaseInfo* i) { return path().on() ? path().release(c, i) : ::xrReleaseSwapchainImage(c, i); }
inline XrResult wait_frame(XrSession s, const XrFrameWaitInfo* i, XrFrameState* o) { return path().on() ? path().wait_frame(s, i, o) : ::xrWaitFrame(s, i, o); }
inline XrResult begin_frame(XrSession s, const XrFrameBeginInfo* i) { return path().on() ? path().begin_frame(s, i) : ::xrBeginFrame(s, i); }
inline XrResult end_frame(XrSession s, const XrFrameEndInfo* i) { return path().on() ? path().end_frame(s, i) : ::xrEndFrame(s, i); }
} // namespace uevr::headset_path
