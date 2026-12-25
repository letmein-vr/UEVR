#pragma once
// FSR for the quad views. The game's FSR (3.1 or 4) goes through one function of AMD's library, ffxDispatch, once per view.
// Read from its description: which view it is, how much of its size it is drawn at, and the depth and movement the frame warp needs.
// The layout is the public one of the FidelityFX API (ffx_upscale.h, MIT); no file of theirs is included here.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "DlssPreset.hpp"

namespace uevr::quad_views {
struct FfxHeader { uint64_t type{}; FfxHeader* next{}; };
struct FfxResource { ID3D12Resource* resource{}; uint32_t type{}, format{}, w{}, h{}, depth{}, mips{}, flags{}, usage{}, state{}; };
struct FfxUpscale {
    static constexpr uint64_t TYPE = 0x00010001;
    FfxHeader header{};
    void* list{};
    FfxResource color{}, depth{}, movement{}, exposure{}, reactive{}, transparency{}, output{};
    std::array<float, 2> shake{}, movement_scale{};
    ViewSize from{}, to{};
    bool sharpen{};
    float sharpness{}, milliseconds{}, pre_exposure{};
    bool reset{};
    float z_near{}, z_far{}, fov{}, metres{};
    uint32_t flags{};
};
static_assert(sizeof(FfxResource) == 48 && offsetof(FfxUpscale, depth) == 72 && offsetof(FfxUpscale, shake) == 360 && offsetof(FfxUpscale, from) == 376 && sizeof(FfxUpscale) == 432);
inline constexpr uint32_t FFX_COMPUTE_READ = 1 << 2;

// The size a view comes out as. The field may be left empty, which means all of the output.
inline ViewSize made_size(const FfxUpscale& call) { return call.to.w != 0 && call.to.h != 0 ? call.to : ViewSize{call.output.w, call.output.h}; }

// Tells the views of a frame apart. They come in the order they are drawn: outer, inner, and with one eye a frame and both sharp
// areas the other eye's inner one last. Calls of any other size are not ours.
class FsrViews {
public:
    struct View { bool inner{}; uint32_t number{}; }; // number: the how manieth of its kind in this frame.
    std::optional<View> next(uint32_t frame, ViewSize size, ViewSize outer, ViewSize inner) {
        if (frame != m_frame) { m_frame = frame; m_count = {}; m_calls = 0; }
        if (size.w == 0 || (size != outer && size != inner)) { return std::nullopt; }
        const uint32_t call = m_calls++;
        const bool is_inner = outer != inner ? size == inner : call % 2 == 1 || (call == 2 && m_three);
        return View{is_inner, m_count[is_inner]++};
    }
    void three_views(bool three) { m_three = three; }
private:
    uint32_t m_frame{UINT32_MAX}, m_calls{};
    std::array<uint32_t, 2> m_count{};
    bool m_three{};
};
} // namespace uevr::quad_views
