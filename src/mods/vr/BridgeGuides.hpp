#pragma once
// With the frame warp one eye is made, not drawn, so OFXR-Bridge finds no DLSS call for it and generates nothing. Here it is told of both
// eyes itself, through the interface it has for that (its provider_api.hpp, version 2). Its copies are recorded in our list, before the list is submitted.
#include <windows.h>
#include <d3d12.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "../../utility/Logging.hpp"
#include "FrameWarp.hpp"

namespace uevr::quad_views {
class BridgeGuides {
public:
    // The states and the order matter: the left eye first, for the bridge tells the two apart by where their halves begin.
    // sheets: the outer and the inner views' pictures, for their sizes. near_z: in the game's units.
    bool publish(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, const WarpGuides& guides, const Layout& layout, const std::array<ID3D12Resource*, 2>& sheets, double near_z) {
        if (!guides.done() || queue == nullptr || list == nullptr || !(near_z > 0)) { return false; }
        if (m_publish == nullptr) {
            const auto bridge = GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll");
            m_publish = bridge != nullptr ? (Publish)GetProcAddress(bridge, "OFXR_PublishDlssGuidesV2") : nullptr;
            if (m_publish == nullptr) { SPDLOG_WARN_ONCE("[BridgeGuides] This OFXR-Bridge takes no movement from others: no frame generation with the frame warp"); return false; }
        }
        const auto now = std::chrono::steady_clock::now();
        const float ms = m_before ? std::clamp(std::chrono::duration<float, std::milli>(now - *m_before).count(), 1.0f, 200.0f) : 22.2f;
        m_before = now;
        Microsoft::WRL::ComPtr<ID3D12Device> device{};
        if (FAILED(guides.motion(false)->GetDevice(IID_PPV_ARGS(&device)))) { return false; }
        uint32_t taken{};
        for (const bool inner : {false, true}) {
            const auto size = guides.size(inner);
            for (uint32_t eye = 0; eye < 2; ++eye) {
                Publication p{};
                p.stream = 0x5156'4551'0000'0001ull + (inner ? 2 : 0) + eye;
                p.output = sheets[inner];
                p.motion_vectors = guides.motion(inner);
                p.producer_queue = queue;
                p.producer_command_list = list;
                p.output_width = inner ? layout.view_w : layout.outer_w; p.output_height = inner ? layout.view_h : layout.outer_h;
                p.output_x = eye * p.output_width;
                p.motion_x = p.depth_x = eye * size.w;
                p.motion_width = p.depth_width = size.w; p.motion_height = p.depth_height = size.h;
                p.reset = guides.first() ? 1 : 0;
                p.depth = guides.depth(inner);
                p.frame_time_delta_ms = ms;
                p.camera_near = float(near_z); p.camera_far = float(near_z * 10000); // As BridgeCamera.hpp says it.
                p.depth_inverted = 1;
                p.verified_native_device = device.Get();
                taken += m_publish(&p) != 0;
            }
        }
        ++m_frames; m_refused += 4 - taken; m_firsts += guides.first();
        SPDLOG_INFO_EVERY_N_SEC(10, "[BridgeGuides] Movement of both eyes handed over for {} frames, {} of them the first of a row; views refused {}", m_frames, m_firsts, m_refused);
        return taken == 4;
    }

private:
    struct Publication { // OFXR_DlssGuidePublicationV2
        uint32_t struct_size{sizeof(Publication)}, api_version{2};
        uint64_t stream{};
        ID3D12Resource *output{}, *motion_vectors{};
        ID3D12CommandQueue* producer_queue{};
        ID3D12GraphicsCommandList* producer_command_list{};
        uint32_t output_x{}, output_y{}, output_width{}, output_height{}, motion_x{}, motion_y{}, motion_width{}, motion_height{};
        float scale_x{1}, scale_y{1}, jitter_x{}, jitter_y{};
        uint32_t resource_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        int32_t jittered{}, reset{};
        ID3D12Resource* depth{};
        uint32_t depth_x{}, depth_y{}, depth_width{}, depth_height{}, depth_resource_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        float frame_time_delta_ms{}, camera_near{}, camera_far{};
        int32_t depth_inverted{}, depth_infinite{};
        ID3D12Device* verified_native_device{};
    };
    static_assert(offsetof(Publication, output_x) == 48 && offsetof(Publication, resource_state) == 96 && offsetof(Publication, depth) == 112 && offsetof(Publication, verified_native_device) == 160 && sizeof(Publication) == 168);
    using Publish = int (*)(const Publication*);
    Publish m_publish{};
    std::optional<std::chrono::steady_clock::time_point> m_before{};
    uint32_t m_frames{}, m_refused{}, m_firsts{};
};
} // namespace uevr::quad_views
