#pragma once
// DLSS runs once per view, and most of its cost does not depend on the size. The two outer quad views are enlarged and lie
// outside the gaze, so they can use NVIDIA's older, faster model (preset F) while the sharp area keeps the game's own choice.
// The model is chosen when a DLSS instance is made, from hints in its parameter object. No NVIDIA file is included here: the
// interface below is the public one of the DLSS SDK, whose order of functions is fixed.
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

struct ID3D11Resource;
struct ID3D12Resource;

namespace uevr::quad_views {
struct NgxParameters {
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual uint32_t Get(const char*, unsigned long long*) const = 0;
    virtual uint32_t Get(const char*, float*) const = 0;
    virtual uint32_t Get(const char*, double*) const = 0;
    virtual uint32_t Get(const char*, unsigned int*) const = 0;
    virtual uint32_t Get(const char*, int*) const = 0;
    virtual uint32_t Get(const char*, ID3D11Resource**) const = 0;
    virtual uint32_t Get(const char*, ID3D12Resource**) const = 0;
    virtual uint32_t Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};

struct ViewSize { uint32_t w{}, h{}; bool operator==(const ViewSize&) const = default; };
enum class FastDlss : uint32_t { NOWHERE, SURROUNDINGS, EVERYWHERE };

// Puts the hint in for as long as it lives, and what was there before back afterwards.
class FastDlssHint {
public:
    static constexpr int SUPER_SAMPLING = 1;
    static constexpr unsigned int PRESET_F = 6, OK = 1;
    static constexpr std::array<const char*, 6> HINTS{"DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.UltraQuality", "DLSS.Hint.Render.Preset.Quality",
        "DLSS.Hint.Render.Preset.Balanced", "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance"};
    // outer, inner: what those views come out as. Of equal sizes nothing tells them apart, so then neither changes.
    FastDlssHint(int feature, NgxParameters* parameters, FastDlss where, ViewSize outer, ViewSize inner) {
        if (feature != SUPER_SAMPLING || parameters == nullptr || where == FastDlss::NOWHERE || outer.w == 0 || outer.h == 0) { return; }
        ViewSize out{};
        if (parameters->Get("OutWidth", &out.w) != OK || parameters->Get("OutHeight", &out.h) != OK) { return; }
        const bool wanted = where == FastDlss::EVERYWHERE ? out == outer || out == inner : out == outer && outer != inner;
        if (!wanted) { return; }
        m_parameters = parameters;
        for (size_t i = 0; i < HINTS.size(); ++i) {
            if (parameters->Get(HINTS[i], &m_before[i]) != OK) { m_before[i] = 0; } // 0 is DLSS's own choice.
            parameters->Set(HINTS[i], PRESET_F);
        }
    }
    ~FastDlssHint() { if (m_parameters != nullptr) { for (size_t i = 0; i < HINTS.size(); ++i) { m_parameters->Set(HINTS[i], m_before[i]); } } }
    FastDlssHint(const FastDlssHint&) = delete;
    FastDlssHint& operator=(const FastDlssHint&) = delete;
    bool used() const { return m_parameters != nullptr; }
private:
    NgxParameters* m_parameters{};
    std::array<unsigned int, 6> m_before{};
};

// Ray Reconstruction (DLSS that also takes the grain out of the lighting) for the outer views alone. The game asks for it for
// every view. At full size it costs far more than it gives there, so the sharp area gets ordinary DLSS under the same name: the
// textures it is run with have the same names in both.
inline std::atomic<int> g_test_edge_rr{-1}; // -1: as in the menu.
inline constexpr int RAY_RECONSTRUCTION = 13, AUTO_EXPOSURE = 1 << 6;
inline int feature_for(int asked, bool edges_only, ViewSize out, ViewSize outer, ViewSize inner) {
    return asked == RAY_RECONSTRUCTION && edges_only && out.w != 0 && out == inner && inner != outer ? FastDlssHint::SUPER_SAMPLING : asked;
}

// The sun's soft shadows are grainy with few rays, and at the edges, drawn small, the grain is coarse.
inline std::atomic<int> g_test_sun_rays{32};

// A DLSS level of their own for the outer views: how much of its size such a view is drawn at. 0 is the game's own level.
inline std::atomic<int> g_test_outer_level{-1}; // -1: as in the menu.
inline constexpr std::array<float, 5> OUTER_LEVELS{0.0f, 0.667f, 0.58f, 0.5f, 0.334f};
// games: the game's own share, 0 while not known. Only ever lower than that; nothing: leave the view alone.
inline float outer_share(uint32_t level, float games) {
    const float wanted = level < OUTER_LEVELS.size() ? OUTER_LEVELS[level] : 0.0f;
    return wanted > 0.0f && games > 0.0f && games <= 1.001f && wanted < games * 0.98f ? wanted : 0.0f;
}
// NVIDIA's number for the level nearest to such a share.
inline int level_number(float share) { return share > 0.9f ? 5 : share > 0.62f ? 2 : share > 0.54f ? 1 : share > 0.42f ? 0 : 3; }
// FSceneViewInitOptions::OverridePrimaryResolutionFraction in Stalker 2, from the options' ViewFamily on. Known by its value and its
// neighbours' as the engine makes them, or nothing is touched.
inline float* find_share_override(void* family) {
    constexpr size_t LOD_FACTOR = 0x140, FOV = 0x164, OVERRIDE = 0x180;
    auto* const at = static_cast<uint8_t*>(family);
    const auto value = [at](size_t offset) { float f{}; std::memcpy(&f, at + offset, sizeof(f)); return f; };
    const bool known = value(OVERRIDE) == -1.0f && value(OVERRIDE + 4) == 1.0f && value(OVERRIDE + 8) == 1.0f && value(LOD_FACTOR) > 0.0f && value(LOD_FACTOR) < 100.0f &&
        value(FOV) > 1.0f && value(FOV) < 180.0f;
    return known ? reinterpret_cast<float*>(at + OVERRIDE) : nullptr;
}
} // namespace uevr::quad_views
