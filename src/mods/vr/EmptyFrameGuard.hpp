#pragma once
// OFXR-Bridge ends a frame WITHOUT any picture when no new one is ready in time and it may not repeat its last one (it lets go of
// pictures that a newer one has overtaken, and then its last one no longer counts). SteamVR shows that as black: the whole picture
// flickered, 50 times in 20 s with frame generation off, 3 times with DLSS-G. Here such a frame shows the last picture again instead.
#include <windows.h>
#include <openxr/openxr.h>
#include <safetyhook.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include "HeadsetPath.hpp"

namespace uevr::empty_frames {
class Guard {
public:
    static Guard& get() { static auto* const instance = new Guard{}; return *instance; } // Never destroyed, the bridge's threads outlive us.

    // Once there is a session. Does nothing without the bridge or without SteamVR.
    // `straight`: what the way past the bridge needs of us (HeadsetPath.hpp); without `wanted` there is none.
    void install(XrInstance instance, headset_path::Path::Setup straight = {}) {
        std::scoped_lock _{m_mutex};
        if (m_tried || GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll") == nullptr) { return; }
        const auto steamvr = GetModuleHandleW(L"vrclient_x64.dll");
        wchar_t off[4]{};
        if (steamvr == nullptr || (GetEnvironmentVariableW(L"UEVR_TEST_EMPTY", off, 4) != 0 && off[0] == L'0')) { return; } // Test runs: 0 = as before.
        m_tried = true;
        // Asked of SteamVR itself: the loader would give the first layer's function, and the bridge calls the one below it.
        struct LoaderInfo { int32_t type{1}; uint32_t version{1}; size_t size{sizeof(LoaderInfo)}; uint32_t min_interface{1}, max_interface{1}; XrVersion min_api{XR_MAKE_VERSION(1, 0, 0)}, max_api{XR_MAKE_VERSION(1, 0x3ff, 0xfff)}; } info{};
        struct Request { int32_t type{3}; uint32_t version{1}; size_t size{sizeof(Request)}; uint32_t interface_version{}; XrVersion api{}; PFN_xrGetInstanceProcAddr get{}; } request{};
        const auto negotiate = (XrResult(XRAPI_PTR*)(const LoaderInfo*, Request*))GetProcAddress(steamvr, "xrNegotiateLoaderRuntimeInterface");
        if (negotiate == nullptr || XR_FAILED(negotiate(&info, &request)) || request.get == nullptr) { spdlog::warn("[EmptyFrames] SteamVR's functions not found"); return; }
        const auto hook = [&](const char* name, void* ours, safetyhook::InlineHook& out) {
            PFN_xrVoidFunction f{};
            if (XR_FAILED(request.get(instance, name, &f)) || f == nullptr) { return false; }
            out = safetyhook::create_inline((void*)f, ours);
            return bool(out);
        };
        // The end of a swapchain first: a picture must never be repeated without it.
        const bool ok = hook("xrDestroySwapchain", (void*)&on_destroy, m_destroy) && hook("xrEndSession", (void*)&on_end_session, m_end_session) && hook("xrEndFrame", (void*)&on_end, m_end);
        spdlog::info("[EmptyFrames] {}", ok ? "On" : "Could not be set up");
        if (!ok || !straight.wanted) { return; }
        const auto find = [&](const char* name, auto& out) { PFN_xrVoidFunction f{}; const bool found = XR_SUCCEEDED(request.get(instance, name, &f)) && f != nullptr; out = (std::remove_reference_t<decltype(out)>)f; return found; };
        auto& calls = straight.straight;
        if (!find("xrCreateSwapchain", calls.create) || !find("xrDestroySwapchain", calls.destroy) || !find("xrEnumerateSwapchainImages", calls.images) || !find("xrAcquireSwapchainImage", calls.acquire) ||
            !find("xrWaitSwapchainImage", calls.wait_image) || !find("xrReleaseSwapchainImage", calls.release) || !hook("xrBeginFrame", (void*)&on_begin, m_begin) || !hook("xrWaitFrame", (void*)&on_wait, m_wait)) {
            spdlog::warn("[HeadsetPath] Not there: SteamVR's functions could not all be reached");
            return;
        }
        calls.wait = [this](XrSession s, const XrFrameWaitInfo* i, XrFrameState* o) { return m_wait.call<XrResult>(s, i, o); };
        calls.begin = [this](XrSession s, const XrFrameBeginInfo* i) { return m_begin.call<XrResult>(s, i); };
        calls.end = [this](XrSession s, const XrFrameEndInfo* i) {
            count(*i);
            { std::scoped_lock _{m_mutex}; if (!m_layers.empty()) { forget(); } } // The bridge must not show its old picture again afterwards.
            return m_end.call<XrResult>(s, i);
        };
        straight.bridged = headset_path::loader_calls();
        headset_path::path().setup(std::move(straight));
        spdlog::info("[HeadsetPath] Ready");
    }

private:
    static constexpr uint32_t MOST_IN_A_ROW = 30; // A third of a second. After that black is meant (headset taken off, game closing).
    struct Views { std::vector<XrCompositionLayerProjectionView> views; std::vector<XrCompositionLayerDepthInfoKHR> depths; XrCompositionLayerProjection layer; };

    static XrResult XRAPI_PTR on_wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
        auto& path = headset_path::path();
        if (path.bridge_wait(state)) { return XR_SUCCESS; }
        const auto result = get().m_wait.call<XrResult>(session, info, state);
        if (XR_FAILED(result)) { path.bridge_wait_failed(); }
        return result;
    }
    static XrResult XRAPI_PTR on_begin(XrSession session, const XrFrameBeginInfo* info) { return headset_path::path().bridge_begin() ? XR_SUCCESS : get().m_begin.call<XrResult>(session, info); }
    static XrResult XRAPI_PTR on_end(XrSession session, const XrFrameEndInfo* info) {
        auto& path = headset_path::path();
        if (path.bridge_end()) { return XR_SUCCESS; }
        const auto result = get().end(session, info);
        path.bridge_ended();
        return result;
    }
    static XrResult XRAPI_PTR on_destroy(XrSwapchain chain) {
        auto& self = get();
        { std::scoped_lock _{self.m_mutex}; if (std::find(self.m_chains.begin(), self.m_chains.end(), chain) != self.m_chains.end()) { self.forget(); } }
        return self.m_destroy.call<XrResult>(chain);
    }
    static XrResult XRAPI_PTR on_end_session(XrSession session) {
        auto& self = get();
        { std::scoped_lock _{self.m_mutex}; self.forget(); }
        headset_path::path().session_ended();
        return self.m_end_session.call<XrResult>(session);
    }

    XrResult end(XrSession session, const XrFrameEndInfo* info) {
        if (info == nullptr) { return m_end.call<XrResult>(session, info); }
        count(*info);
        if (info->layerCount != 0) {
            const auto result = m_end.call<XrResult>(session, info);
            std::scoped_lock _{m_mutex};
            if (result == XR_SUCCESS) { remember(session, *info); m_in_a_row = 0; } else { forget(); }
            return result;
        }
        std::unique_lock lock{m_mutex}; // Held over the call: no swapchain of it may go meanwhile.
        ++m_empty;
        if (!m_layers.empty() && m_session == session && m_in_a_row < MOST_IN_A_ROW) {
            ++m_in_a_row;
            auto again = *info;
            again.layerCount = (uint32_t)m_layers.size();
            again.layers = m_layers.data();
            again.environmentBlendMode = m_blend;
            const auto result = m_end.call<XrResult>(session, &again);
            if (XR_SUCCEEDED(result)) { ++m_repeated; tell(); return result; }
            m_refused = result; // Nothing was ended then: the empty one after all.
            forget();
        }
        tell();
        lock.unlock();
        return m_end.call<XrResult>(session, info);
    }
    // What really reaches the headset, made pictures too: SteamVR shows one per step. The same head twice running is the same picture again.
    void count(const XrFrameEndInfo& info) {
        std::scoped_lock _{m_count_mutex};
        const auto now = std::chrono::steady_clock::now();
        XrPosef head{};
        for (uint32_t i = 0; i < info.layerCount; ++i) {
            if (const auto* l = (const XrCompositionLayerProjection*)info.layers[i]; l != nullptr && l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && l->viewCount != 0) { head = l->views[0].pose; break; }
        }
        if (m_shown_time != 0 && info.displayTime > m_shown_time) {
            const auto step = info.displayTime - m_shown_time;
            if (step > 4'000'000) { m_step = m_step == 0 ? step : (std::min)(m_step, step); }
            if (m_step != 0) { const auto missed = (step + m_step / 2) / m_step - 1; m_missed += (uint32_t)missed; m_rows += missed > 0; m_longest = (std::max)(m_longest, (uint32_t)missed); }
        }
        m_same += info.layerCount != 0 && std::memcmp(&head, &m_head, sizeof(head)) == 0;
        m_head = head; m_shown_time = info.displayTime; ++m_shown;
        if (m_count_begun == std::chrono::steady_clock::time_point{}) { m_count_begun = now; }
        const auto seconds = std::chrono::duration<double>(now - m_count_begun).count();
        if (seconds < 10) { return; }
        spdlog::info("[Shown] {:.1f} pictures a second at a step of {:.1f} ms; steps without a new one: {} left out (in {} places, at most {} running), {} the same picture again", m_shown / seconds, m_step / 1e6, m_missed, m_rows, m_longest, m_same);
        m_count_begun = now; m_shown = m_missed = m_rows = m_longest = m_same = 0;
    }
    void forget() { m_layers.clear(); m_views.clear(); m_quads.clear(); m_chains.clear(); m_session = XR_NULL_HANDLE; }
    // A copy of its own of everything a layer points at. Kinds that nobody sends here are left out.
    void remember(XrSession session, const XrFrameEndInfo& info) {
        forget();
        for (uint32_t i = 0; i < info.layerCount; ++i) {
            const auto* const base = info.layers[i];
            if (base == nullptr) { continue; }
            if (base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto& from = *(const XrCompositionLayerProjection*)base;
                auto& to = m_views.emplace_back();
                to.layer = from; to.layer.next = nullptr;
                to.views.assign(from.views, from.views + from.viewCount);
                to.depths.reserve(from.viewCount);
                for (auto& view : to.views) {
                    const auto* next = (const XrBaseInStructure*)view.next;
                    view.next = nullptr;
                    m_chains.push_back(view.subImage.swapchain);
                    for (; next != nullptr; next = next->next) {
                        if (next->type != XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) { continue; }
                        auto& depth = to.depths.emplace_back(*(const XrCompositionLayerDepthInfoKHR*)next);
                        depth.next = nullptr; view.next = &depth;
                        m_chains.push_back(depth.subImage.swapchain);
                        break;
                    }
                }
                to.layer.views = to.views.data();
                m_layers.push_back((const XrCompositionLayerBaseHeader*)&to.layer);
            } else if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                auto& to = m_quads.emplace_back(*(const XrCompositionLayerQuad*)base);
                to.next = nullptr;
                m_chains.push_back(to.subImage.swapchain);
                m_layers.push_back((const XrCompositionLayerBaseHeader*)&to);
            }
        }
        m_session = session;
        m_blend = info.environmentBlendMode;
    }
    void tell() {
        const auto now = std::chrono::steady_clock::now();
        if (now < m_next_tell) { return; }
        m_next_tell = now + std::chrono::seconds(m_told++ < 5 ? 3 : 60);
        spdlog::info("[EmptyFrames] {} frames came without a picture; the last picture shown again for {} (last refusal {})", m_empty, m_repeated, (int)m_refused);
    }

    std::mutex m_mutex{}, m_count_mutex{};
    XrPosef m_head{};
    XrTime m_shown_time{};
    int64_t m_step{};
    uint32_t m_shown{}, m_missed{}, m_rows{}, m_longest{}, m_same{};
    std::chrono::steady_clock::time_point m_count_begun{};
    bool m_tried{};
    safetyhook::InlineHook m_end{}, m_destroy{}, m_end_session{}, m_begin{}, m_wait{};
    std::deque<Views> m_views{}; // Deques: the layers' addresses stay.
    std::deque<XrCompositionLayerQuad> m_quads{};
    std::vector<const XrCompositionLayerBaseHeader*> m_layers{};
    std::vector<XrSwapchain> m_chains{};
    XrSession m_session{XR_NULL_HANDLE};
    XrEnvironmentBlendMode m_blend{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
    uint32_t m_in_a_row{}, m_empty{}, m_repeated{}, m_told{};
    XrResult m_refused{XR_SUCCESS};
    std::chrono::steady_clock::time_point m_next_tell{};
};
} // namespace uevr::empty_frames
