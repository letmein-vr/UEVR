#pragma once
// Finds, in Stalker 2's code, what has to change before the renderer accepts four views. Only searching:
// nothing here writes, so tests/QuadViewsTests.cpp can run it on the game's file.
#include <string_view>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace uevr::quad_views::stalker2 {
// FViewInfo and FSceneViewFamily in this build (UE 5.5.4).
inline constexpr size_t VIEW_SIZE = 0xE4E0, VIEW_FAMILY = 0x8, VIEW_IS_CUBE = 0x1CF9, VIEW_STEREO_PASS = 0x16E0, VIEW_PRIMARY_INDEX = 0x16E8;
inline constexpr size_t FAMILY_VIEWS = 0x8, FAMILY_VIEW_COUNT = 0x10, VIEW_PLACE = 0xBF0; // The last: where the view is seen from, doubles.

// Lumen turns itself off when `Views.Num() > 2 && !Views[0]->bIsSceneCaptureCube`. The compiler put a copy in
// every function that asks: cmp dword [r+10h],3 / jge X, where X soon tests that very flag.
// The result is where the 3 is, as an offset into `code`.
inline constexpr size_t LUMEN_GATES = 5;
inline constexpr uint8_t LUMEN_LIMIT_OLD = 3, LUMEN_LIMIT_NEW = 5;
inline std::vector<size_t> find_lumen_gates(std::span<const uint8_t> code) {
    std::vector<size_t> found{};
    for (size_t i = 0; i + 10 <= code.size(); ++i) {
        const auto* p = code.data() + i;
        if (p[0] != 0x83 || p[1] < 0x78 || p[1] > 0x7F || p[1] == 0x7C || p[2] != FAMILY_VIEW_COUNT ||
            (p[3] != LUMEN_LIMIT_OLD && p[3] != LUMEN_LIMIT_NEW) || p[4] != 0x0F || p[5] != 0x8D) { continue; }
        int32_t jump{};
        std::memcpy(&jump, p + 6, sizeof(jump));
        const auto target = int64_t(i) + 10 + jump;
        if (target < 0 || target + 24 > int64_t(code.size())) { continue; }
        // cmp byte [r+1CF9h],0
        for (size_t k = 0; k + 7 <= 24; ++k) {
            const auto* q = code.data() + target + k;
            uint32_t offset{};
            std::memcpy(&offset, q + 2, sizeof(offset));
            if (q[0] == 0x80 && q[1] >= 0xB8 && q[1] <= 0xBF && offset == VIEW_IS_CUBE && q[6] == 0) { found.push_back(i + 3); break; }
        }
    }
    return found;
}

// FVisibleLightInfo::FindShadowClipmapForView(View), the whole loop up to the call that asks for a primary view.
// Any view that is not primary gets the first clipmap, which belongs to the left eye.
inline constexpr std::array<uint8_t, 85> CLIPMAP_LOOKUP{
    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF, 0x48, 0x63, 0x41, 0x58, 0x48, 0x85, 0xC0, 0x74, 0x3C, 0x48,
    0x8B, 0x4F, 0x50, 0x48, 0xC1, 0xE0, 0x04, 0x31, 0xD2, 0x4C, 0x8B, 0x0C, 0x11, 0x4D, 0x39, 0x41, 0x28, 0x75, 0x1F, 0x4C, 0x89, 0x0E,
    0x48, 0x8B, 0x44, 0x11, 0x08, 0x48, 0x89, 0x46, 0x08, 0x48, 0x85, 0xC0, 0x74, 0x04, 0xF0, 0xFF, 0x40, 0x08, 0x48, 0x89, 0xF0, 0x48,
    0x83, 0xC4, 0x28, 0x5F, 0x5E, 0xC3, 0x48, 0x83, 0xC2, 0x10, 0x48, 0x39, 0xD0, 0x75, 0xCE, 0x4C, 0x89, 0xC1, 0xE8};
// Nothing unless there is exactly one.
inline std::optional<size_t> find_clipmap_lookup(std::span<const uint8_t> code) {
    std::optional<size_t> found{};
    for (size_t i = 0; i + CLIPMAP_LOOKUP.size() <= code.size(); ++i) {
        const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, CLIPMAP_LOOKUP[0], code.size() - CLIPMAP_LOOKUP.size() + 1 - i));
        if (hit == nullptr) { break; }
        i = size_t(hit - code.data());
        if (std::memcmp(hit, CLIPMAP_LOOKUP.data(), CLIPMAP_LOOKUP.size()) != 0) { continue; }
        if (found) { return std::nullopt; }
        found = i;
    }
    return found;
}

template <typename T> void set_field(void* object, size_t offset, const T& value) { std::memcpy(static_cast<uint8_t*>(object) + offset, &value, sizeof(value)); }
template <typename T> T field(const void* object, size_t offset) {
    T value{};
    std::memcpy(&value, static_cast<const uint8_t*>(object) + offset, sizeof(value));
    return value;
}
inline int32_t family_view_count(const void* view) {
    const auto* family = field<const void*>(view, VIEW_FAMILY);
    return family != nullptr ? field<int32_t>(family, FAMILY_VIEW_COUNT) : 0;
}
// Two views that are the outer and the inner view of one eye (the frame warp's other eye is not drawn), not two eyes. A third
// one is the other eye's inner view, which stands alone.
inline bool one_eye_views(const void* view) {
    const auto count = view != nullptr ? family_view_count(view) : 0;
    if (count != 2 && count != 3) { return false; }
    const auto* const* const list = field<const uint8_t* const*>(field<const void*>(view, VIEW_FAMILY), FAMILY_VIEWS);
    return list != nullptr && list[0] != nullptr && list[1] != nullptr && field<int32_t>(list[0], VIEW_STEREO_PASS) == 1 && field<int32_t>(list[1], VIEW_STEREO_PASS) == 2 &&
        field<int32_t>(list[1], VIEW_PRIMARY_INDEX) == 0 && std::memcmp(list[0] + VIEW_PLACE, list[1] + VIEW_PLACE, 3 * sizeof(double)) == 0 &&
        (count == 2 || (list[2] != nullptr && field<int32_t>(list[2], VIEW_STEREO_PASS) == 1));
}
inline bool has_quad_views(const void* view) { return view != nullptr && (family_view_count(view) == 4 || one_eye_views(view)); }

// The outer view of an inner one when quad views are drawn, otherwise null.
inline void* outer_view_of(const void* view) {
    if (!has_quad_views(view)) { return nullptr; }
    const auto index = field<int32_t>(view, VIEW_PRIMARY_INDEX);
    if (index < 0 || index >= family_view_count(view)) { return nullptr; }
    auto* const outer = field<void* const*>(field<const void*>(view, VIEW_FAMILY), FAMILY_VIEWS)[index];
    return outer != nullptr && outer != view && field<int32_t>(outer, VIEW_STEREO_PASS) == 1 ? outer : nullptr;
}

// The first of two or four views of a headset, for each of the others. Null for the first itself and for anything else.
inline void* first_view_of(const void* view) {
    const auto count = view != nullptr ? family_view_count(view) : 0;
    if ((count != 2 && count != 4) || field<int32_t>(view, VIEW_STEREO_PASS) == 0) { return nullptr; }
    auto* const* const list = field<void* const*>(field<const void*>(view, VIEW_FAMILY), FAMILY_VIEWS);
    if (list == nullptr || list[0] == nullptr || field<int32_t>(list[0], VIEW_STEREO_PASS) != 1) { return nullptr; }
    for (int i = 1; i < count; ++i) { if (list[i] == view) { return list[0]; } }
    return nullptr;
}

// ---- The mask of the sun's shadows ----
// The game projects a sun shadow map onto the screen once, for the view it was made for, keeps the finished mask in the
// shadow map and uses it again. The inner view has the outer view's shadow map, and that mask is empty where the inner
// view lies: everything there would be in shadow.
inline constexpr size_t CLIPMAP_MASKS = 0x10; // Two textures: ordinary surfaces, hair.
inline constexpr std::array<int16_t, 62> SUN_MASK{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0x44, 0x89, 0xCB, 0x4C, 0x89, 0xC6, 0x49, 0x89, 0xD6, 0x48, 0x89, 0xCF, 0x4C, 0x8B, 0x94, 0x24, 0x18, 0x01, 0x00, 0x00, 0x4C, 0x8B, 0xA4, 0x24, 0x08, 0x01, 0x00, 0x00, 0x8B, 0xAC, 0x24, 0x00, 0x01, 0x00, 0x00, 0x4C, 0x8B, 0x9C, 0x24, 0xF8, 0x00, 0x00, 0x00};
inline std::optional<size_t> find_sun_mask(std::span<const uint8_t> code);

// Calls project() with no finished mask in the shadow map, so that this view gets its own.
template <class Project> void with_own_sun_mask(void* clipmap, Project&& project) {
    const auto kept = field<std::array<void*, 2>>(clipmap, CLIPMAP_MASKS);
    set_field(clipmap, CLIPMAP_MASKS, std::array<void*, 2>{});
    project();
    set_field(clipmap, CLIPMAP_MASKS, kept);
}

// With strand hair in view the engine goes over the shadowed lights a second time, for the hair, and projects the sun's
// shadow for ordinary surfaces again on the way. Nothing reads that one: only the hair is lit in that round. The inner view,
// which cannot use the outer view's finished mask, paid for a whole projection each time.
class SunMaskRounds {
public:
    void begin_frame() { m_count = 0; } // Before the frame's hair is prepared, which is before its lights.
    // Whether this view's projection for ordinary surfaces was made already. Only a view with hair can be asked twice, and hair
    // means that begin_frame() ran for this frame.
    bool is_repeat(const void* view, const void* clipmap, uint32_t input, bool in_advance) {
        if (input != 0 || in_advance || view == nullptr || field<uint8_t>(view, VIEW_HAIR_VALID_FLAG) == 0) { return false; }
        for (size_t i = 0; i < m_count; ++i) { if (m_seen[i] == std::pair{view, clipmap}) { return true; } }
        if (m_count < m_seen.size()) { m_seen[m_count++] = {view, clipmap}; }
        return false;
    }

private:
    static constexpr size_t VIEW_HAIR_VALID_FLAG = 0xCAD8; // View.HairStrandsViewData.bIsValid
    std::array<std::pair<const void*, const void*>, 16> m_seen{};
    size_t m_count{};
};

// ---- The passes drawn for both views of an eye at once ----
// A byte pattern in which -1 matches anything. Nothing unless there is exactly one match.
template <size_t N> std::optional<size_t> find_only(std::span<const uint8_t> code, const std::array<int16_t, N>& pattern) {
    std::optional<size_t> found{};
    for (size_t i = 0; i + N <= code.size(); ++i) {
        const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, pattern[0], code.size() - N + 1 - i));
        if (hit == nullptr) { break; }
        i = size_t(hit - code.data());
        bool same = true;
        for (size_t k = 1; k < N && same; ++k) { same = pattern[k] < 0 || hit[k] == uint8_t(pattern[k]); }
        if (!same) { continue; }
        if (found) { return std::nullopt; }
        found = i;
    }
    return found;
}
inline std::optional<size_t> find_sun_mask(std::span<const uint8_t> code) { return find_only(code, SUN_MASK); }
// The NVIDIA plugin's HandleMaxTickRate(handler, most frames a second): sleeps in the game thread to keep latency low. True: handled.
inline constexpr std::array<int16_t, 65> LATENCY_SLEEP{0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x56,0x57,0x55,0x53,0x48,0x81,0xEC,0xE8,0x01,0x00,0x00,0x0F,0x29,0xBC,0x24,0xD0,0x01,0x00,0x00,0x0F,0x29,0xB4,0x24,0xC0,0x01,0x00,0x00,0x0F,0x28,0xF1,0x48,0x89,0xCE,0x48,0x8B,0x05,-1,-1,-1,-1,0x48,0x31,0xE0,0x48,0x89,0x84,0x24,0xB8,0x01,0x00,0x00,0x48,0x8B,0x01,0xFF,0x50,0x10};
inline std::optional<size_t> find_latency_sleep(std::span<const uint8_t> code) { return find_only(code, LATENCY_SLEEP); }
// RenderPrePass's RenderDepthPass(closure, mesh pass), up to where it reads the number of views. closure+8: the views.
inline constexpr std::array<int16_t, 79> DEPTH_PASS{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xF0, 0x00, 0x00, 0x00,
    0x88, 0x54, 0x24, 0x2F, 0x49, 0x89, 0xCC, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0xE8, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0x79, 0x20,
    0x48, 0x8B, 0x09, 0x49, 0x8B, 0x44, 0x24, 0x08, 0x80, 0x39, 0x00, 0x8B, 0x48, 0x08, 0x4C, 0x89, 0x7C, 0x24, 0x48, 0x0F, 0x84, -1, -1};
inline std::optional<size_t> find_depth_pass(std::span<const uint8_t> code) { return find_only(code, DEPTH_PASS); }
// FViewInfo::CreateViewUniformBuffers(parameters), up to RHICreateUniformBuffer (function 42 of the RHI).
inline constexpr std::array<int16_t, 87> CREATE_VIEW_BUFFERS{
    0x56, 0x57, 0x53, 0xB8, 0xD0, 0x1F, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x48, 0x29, 0xC4, 0x48, 0x89, 0xD7, 0x48, 0x89, 0xCE, 0x48, 0x8B, 0x05, -1, -1, -1, -1,
    0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0xC8, 0x1F, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x4C, 0x8B, 0x48, 0x48, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x48, 0x8B, 0x01,
    0xBA, 0x01, 0x00, 0x00, 0x00, 0x89, 0x54, 0x24, 0x28, 0x89, 0x54, 0x24, 0x20, 0x48, 0x8D, 0x5C, 0x24, 0x40, 0x48, 0x89, 0xDA, 0x49, 0x89, 0xF8, 0xFF, 0x90, 0x50, 0x01};
inline std::optional<size_t> find_create_view_buffers(std::span<const uint8_t> code) { return find_only(code, CREATE_VIEW_BUFFERS); }

// RenderBasePassInternal(renderer, graph, views, ...), up to where it reads the first view's family.
inline constexpr std::array<int16_t, 81> MAIN_PASS{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xB8, 0x03, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x8C, 0x24, 0xA0, 0x03, 0x00, 0x00,
    0x44, 0x0F, 0x29, 0x84, 0x24, 0x90, 0x03, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0x80, 0x03, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0x70, 0x03, 0x00, 0x00, 0x4D, 0x89, 0xCD,
    0x4D, 0x89, 0xC7, 0x48, 0x89, 0xD7, 0x49, 0x89, 0xCC, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, -1, -1};
inline std::optional<size_t> find_main_pass(std::span<const uint8_t> code) { return find_only(code, MAIN_PASS); }
// The three indirect draws fetch their command signature as [[device+0x10]+0x4B0], +0x4B8 and +0x4D0. True if the code
// still does, so those offsets hold. (Indirect compute: +0x4C0 and +0x4C8.)
inline bool has_draw_signatures(std::span<const uint8_t> code) {
    for (const uint8_t low : {0xB0, 0xB8, 0xD0}) {
        const std::array<uint8_t, 11> load{0x48, 0x8B, 0x52, 0x10, 0x48, 0x8B, 0x92, low, 0x04, 0x00, 0x00};
        if (std::search(code.begin(), code.end(), std::boyer_moore_horspool_searcher(load.begin(), load.end())) == code.end()) { return false; }
    }
    return true;
}

// RenderLightFunctionForMaterial(renderer, graph, textures, light, mask, material, bool, bool, bool, hair), up to its
// stack cookie. For hair it draws into each view's hair depth without asking whether the view has any.
inline constexpr std::array<int16_t, 79> LIGHT_FUNCTION{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x28, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x84, 0x24, 0x10, 0x02, 0x00, 0x00,
    0x66, 0x0F, 0x7F, 0xBC, 0x24, 0x00, 0x02, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xF0, 0x01, 0x00, 0x00, 0x4C, 0x89, 0x8C, 0x24, 0x80, 0x00, 0x00, 0x00, 0x4C, 0x89, 0x84,
    0x24, 0xB0, 0x00, 0x00, 0x00, 0x49, 0x89, 0xD7, 0x48, 0x8B, 0x94, 0x24, 0x98, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x05, -1, -1, -1, -1};
static_assert(LIGHT_FUNCTION[74] == 0x05 && LIGHT_FUNCTION.back() == -1);
inline constexpr size_t VIEW_LIGHTS = 0x3038, LIGHT_SIZE = 120, LIGHT_FLAGS = 64, LIGHT_ID = 0x34;  // View.VisibleLightInfos; FLightSceneInfo::Id
inline constexpr size_t VIEW_HAIR_VALID = 0xCAD8, VIEW_HAIR_DEPTH = 0xCB08;                         // View.HairStrandsViewData
inline constexpr size_t RENDERER_VIEWS = 960, RENDERER_VIEW_COUNT = 968;
inline std::optional<size_t> find_light_function(std::span<const uint8_t> code) {
    const auto found = find_only(code, LIGHT_FUNCTION);
    if (!found) { return std::nullopt; }
    // The offsets used below must still be the ones it uses.
    const auto body = code.subspan(*found, std::min<size_t>(2465, code.size() - *found));
    for (const uint32_t offset : {uint32_t(VIEW_LIGHTS), uint32_t(VIEW_HAIR_VALID), uint32_t(VIEW_HAIR_DEPTH), uint32_t(RENDERER_VIEWS), uint32_t(RENDERER_VIEW_COUNT)}) {
        std::array<uint8_t, 4> bytes{};
        std::memcpy(bytes.data(), &offset, sizeof(offset));
        if (std::search(body.begin(), body.end(), bytes.begin(), bytes.end()) == body.end()) { return std::nullopt; }
    }
    return found;
}
// Runs draw() with the light hidden from the views that have no hair, which makes the engine leave those views out.
template <class Draw> int without_hairless_views(void* renderer, const void* light, Draw&& draw) {
    std::array<uint8_t*, 8> hidden{};
    int count{};
    auto* const views = field<uint8_t*>(renderer, RENDERER_VIEWS);
    const auto view_count = field<int32_t>(renderer, RENDERER_VIEW_COUNT);
    const auto id = field<int32_t>(light, LIGHT_ID);
    for (int i = 0; views != nullptr && id >= 0 && i < view_count && count < int(hidden.size()); ++i) {
        const auto* const view = views + i * size_t(0xE4E0);
        if (field<uint8_t>(view, VIEW_HAIR_VALID) != 0 && field<const void*>(view, VIEW_HAIR_DEPTH) != nullptr) { continue; }
        auto* const lights = field<uint8_t*>(view, VIEW_LIGHTS);
        if (lights == nullptr) { continue; }
        auto* const flags = lights + LIGHT_SIZE * size_t(id) + LIGHT_FLAGS;
        if ((*flags & 1) != 0) { *flags &= uint8_t(~1u); hidden[count++] = flags; }
    }
    draw();
    for (int i = 0; i < count; ++i) { *hidden[i] |= 1; }
    return count;
}

// ---- One global distance field for all views ----
// UpdateGlobalDistanceFieldVolume(graph, queue, view, scene, distance, lumen, info), up to its stack cookie. It maps the
// surroundings around the camera, in cells far larger than the distance between the eyes, yet does so for every view.
// Views whose history shares one field (the engine does that for cube captures) have it updated once per frame.
inline constexpr std::array<int16_t, 141> DISTANCE_FIELD_UPDATE{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x58, 0x04, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xBC, 0x24, 0x40, 0x04, 0x00,
    0x00, 0x66, 0x44, 0x0F, 0x29, 0xB4, 0x24, 0x30, 0x04, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xAC, 0x24, 0x20, 0x04, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xA4, 0x24, 0x10, 0x04,
    0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x9C, 0x24, 0x00, 0x04, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x94, 0x24, 0xF0, 0x03, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x8C, 0x24,
    0xE0, 0x03, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x84, 0x24, 0xD0, 0x03, 0x00, 0x00, 0x66, 0x0F, 0x29, 0xBC, 0x24, 0xC0, 0x03, 0x00, 0x00, 0x66, 0x0F, 0x29, 0xB4, 0x24,
    0xB0, 0x03, 0x00, 0x00, 0x4C, 0x89, 0x8C, 0x24, 0xF8, 0x00, 0x00, 0x00, 0x4D, 0x89, 0xC5, 0x48, 0x89, 0x94, 0x24, 0x28, 0x01, 0x00, 0x00, 0x49, 0x89, 0xCE, 0x48, 0x8B,
    0x05};
inline constexpr size_t VIEW_STATE = 0x2A60, STATE_DISTANCE_FIELD = 0x1AC8, DISTANCE_FIELD_USERS = 8;
inline std::optional<size_t> find_distance_field_update(std::span<const uint8_t> code) {
    const auto found = find_only(code, DISTANCE_FIELD_UPDATE);
    if (!found) { return std::nullopt; }
    // It must read the field from where the code below swaps it: mov rax,[r8+2A60h] ... mov rdi,[rax+1AC8h]
    const auto body = code.subspan(*found, std::min<size_t>(0x100, code.size() - *found));
    const std::array<uint8_t, 7> state{0x49, 0x8B, 0x80, 0x60, 0x2A, 0x00, 0x00}, field_read{0x48, 0x8B, 0xB8, 0xC8, 0x1A, 0x00, 0x00};
    const auto at = std::search(body.begin(), body.end(), state.begin(), state.end());
    return std::search(at, body.end(), field_read.begin(), field_read.end()) != body.end() ? found : std::nullopt;
}
// Makes this view use the first view's field. Returns its own, which has one user less now; null if there was nothing to do.
inline void* share_distance_field(const void* view) {
    const auto count = view != nullptr ? family_view_count(view) : 0;
    if (count != 2 && count != 4) { return nullptr; }
    const auto* const first = field<const void* const*>(field<const void*>(view, VIEW_FAMILY), FAMILY_VIEWS)[0];
    if (first == nullptr || first == view || field<int32_t>(first, VIEW_STEREO_PASS) == 0 || field<int32_t>(view, VIEW_STEREO_PASS) == 0) { return nullptr; }
    auto* const from = field<uint8_t*>(first, VIEW_STATE);
    auto* const to = field<uint8_t*>(view, VIEW_STATE);
    if (from == nullptr || to == nullptr || from == to) { return nullptr; }
    auto* const shared = field<uint8_t*>(from, STATE_DISTANCE_FIELD);
    auto* const own = field<uint8_t*>(to, STATE_DISTANCE_FIELD);
    if (shared == nullptr || own == nullptr || shared == own) { return nullptr; }
    std::atomic_ref{*reinterpret_cast<int32_t*>(shared + DISTANCE_FIELD_USERS)}.fetch_add(1);
    std::memcpy(to + STATE_DISTANCE_FIELD, &shared, sizeof(shared));
    return own;
}
// As the engine does it: the last user deletes it.
inline void release_distance_field(void* data) {
    if (std::atomic_ref{*reinterpret_cast<int32_t*>(static_cast<uint8_t*>(data) + DISTANCE_FIELD_USERS)}.fetch_sub(1) == 1) {
        (*static_cast<void* (***)(void*, uint32_t)>(data))[0](data, 1);
    }
}

// ---- The light in smoke, dust and particles: one volume for all views ----
// The engine lights a box of the world around each eye's outer view, twice (near and far), blurs it, and every transparent
// surface reads it. The eyes are centimetres apart and a cell is far larger, so one box serves all. The engine also blurs
// the outer view's volume again for the inner view, and adds the lights of particles to it once more: neither is wanted.
// FViewInfo::CalcTranslucencyLightingVolumeBounds(view, boxes, count), FilterTranslucencyLightingVolume(graph, views, volumes)
// and InjectSimpleTranslucencyLightingVolumeArray(graph, view, index, count, volumes, lights).
inline constexpr std::array<int16_t, 163> LIT_BOX{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xF8, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xBC, 0x24, 0xE0, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xB4, 0x24, 0xD0, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xAC, 0x24, 0xC0, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xA4, 0x24, 0xB0, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x9C, 0x24, 0xA0, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x94, 0x24, 0x90, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x8C, 0x24, 0x80, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x84, 0x24, 0x70, 0x01, 0x00, 0x00, 0x66, 0x0F, 0x29, 0xBC, 0x24, 0x60, 0x01, 0x00, 0x00, 0x66, 0x0F, 0x29, 0xB4, 0x24, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0x48, 0x01, 0x00, 0x00, 0x45, 0x85, 0xC0, 0x0F, 0x8E, 0x0D, 0x06, 0x00, 0x00, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF, 0x44, 0x89, 0xC3, 0x4C, 0x8D, 0xB4, 0x24, 0x90, 0x00, 0x00, 0x00, 0x45, 0x31, 0xFF};
inline constexpr std::array<int16_t, 96> BLUR_LIGHT{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x8C, 0x24, 0xF0, 0x00, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x7F, 0x84, 0x24, 0xE0, 0x00, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0xD0, 0x00, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xC0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0xB8, 0x00, 0x00, 0x00, 0x83, 0x3D, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
inline constexpr std::array<int16_t, 96> PARTICLE_LIGHTS{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x98, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xB4, 0x24, 0x80, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xAC, 0x24, 0x70, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xA4, 0x24, 0x60, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x9C, 0x24, 0x50, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x94, 0x24, 0x40, 0x01, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x7F, 0x8C, 0x24, 0x30, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x84, 0x24, 0x20, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0x10, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0x00};
inline constexpr std::array<size_t, 2> LIGHT_VOLUMES{0, 32}; // Two arrays of textures (near and far of each eye), with room for two inside.
inline constexpr size_t VOLUMES_HEAP = 16, VOLUMES_NUM = 24;
struct FogLightCode { size_t box{}, blur{}, particles{}; };
inline std::optional<FogLightCode> find_fog_light(std::span<const uint8_t> code) {
    const auto box = find_only(code, LIT_BOX), blur = find_only(code, BLUR_LIGHT), particles = find_only(code, PARTICLE_LIGHTS);
    if (!box || !blur || !particles) { return std::nullopt; }
    return FogLightCode{*box, *blur, *particles};
}
// The view whose volume this one uses: the first of two or four, null for that one itself and for anything else.
inline const void* light_volume_owner(const void* view) {
    const auto count = view != nullptr ? family_view_count(view) : 0;
    if (count != 2 && count != 4) { return nullptr; }
    const auto* const first = field<const void* const*>(field<const void*>(view, VIEW_FAMILY), FAMILY_VIEWS)[0];
    return first != nullptr && first != view && field<int32_t>(first, VIEW_STEREO_PASS) == 1 && field<int32_t>(view, VIEW_STEREO_PASS) != 0 ? first : nullptr;
}
// Are these the views and volumes of two eyes, laid out as expected?
inline bool two_light_volumes(const void* data, int32_t count, const void* volumes) {
    if (data == nullptr || volumes == nullptr || (count != 2 && count != 4)) { return false; }
    const auto* const views = static_cast<const uint8_t*>(data);
    for (int32_t i = 1; i < count; ++i) { if (light_volume_owner(views + i * VIEW_SIZE) != views) { return false; } }
    for (const auto at : LIGHT_VOLUMES) { if (field<int32_t>(volumes, at + VOLUMES_NUM) != 4 || field<void*>(volumes, at + VOLUMES_HEAP) == nullptr) { return false; } }
    return true;
}
// Gives the second eye the first one's textures. Nobody reads its own any more, so the engine leaves out the work on them.
inline void share_light_volumes(const void* volumes) {
    for (const auto at : LIGHT_VOLUMES) { auto* const list = field<void**>(volumes, at + VOLUMES_HEAP); list[2] = list[0]; list[3] = list[1]; }
}

// ---- Distant shadows: what may cast one is sorted once per eye ----
// CullDistanceFieldObjectsForLight(graph, view, light, kind, world to shadow, planes..., and two blocks it fills in) sorts
// objects into tiles of the light's view. An inner view gets the shadow that was set up for its outer view, so its sorting
// starts from the same numbers and ends in the same lists.
inline constexpr std::array<int16_t, 140> SORT_SHADOW_CASTERS{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x78, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xBC, 0x24, 0x60, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xB4, 0x24, 0x50, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xAC, 0x24, 0x40, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xA4, 0x24, 0x30, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x9C, 0x24, 0x20, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x94, 0x24, 0x10, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x8C, 0x24, 0x00, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x84, 0x24, 0xF0, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0xE0, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xD0, 0x01, 0x00, 0x00, 0x4D, 0x89, 0xC5, 0x48, 0x89, 0xD3, 0x49, 0x89, 0xCE, 0x48, 0x8B, 0xBC, 0x24, 0x28, 0x03, 0x00, 0x00, 0x48, 0x8B, 0x8C, 0x24, 0x20, 0x03, 0x00, 0x00, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48};
struct CasterSort { // The arguments, as the engine passes them.
    void* graph{}; const void* view{}; const void* light{}; int32_t kind{}; const void* to_shadow{}; int32_t planes{}; const void* plane_data{}; const void* plane_origin{};
    const void* sphere{}; float radius{}; bool direct{}, heightfields{}; const void* objects{}; void* list{}; void* tiles{}; const void* extra{};
};
class ShadowCasters {
public:
    static constexpr size_t LIST_SIZE = 32, TILES_SIZE = 104;
    void begin_frame() { m_count = 0; } // Whatever is kept belongs to one frame's graph.
    // True: this is an inner view's sorting, and its outer view's result now stands in for it.
    // both_eyes: the right eye uses the left one's shadows too.
    bool reuse(const CasterSort& sort, bool both_eyes) const {
        const auto* const outer = both_eyes ? first_view_of(sort.view) : outer_view_of(sort.view);
        if (outer == nullptr) { return false; }
        const auto wanted = key(sort, outer);
        for (size_t i = 0; i < m_count; ++i) {
            if (std::memcmp(&m_kept[i].key, &wanted, sizeof(wanted)) != 0) { continue; }
            std::memcpy(sort.list, m_kept[i].list.data(), LIST_SIZE);
            std::memcpy(sort.tiles, m_kept[i].tiles.data(), TILES_SIZE);
            return true;
        }
        return false;
    }
    void keep(const CasterSort& sort, bool both_eyes) {
        const auto count = family_view_count(sort.view);
        if (m_count == m_kept.size() || (!has_quad_views(sort.view) && !(both_eyes && count == 2)) || (both_eyes ? first_view_of(sort.view) : outer_view_of(sort.view)) != nullptr) { return; }
        auto& kept = m_kept[m_count++];
        kept.key = key(sort, sort.view);
        std::memcpy(kept.list.data(), sort.list, LIST_SIZE);
        std::memcpy(kept.tiles.data(), sort.tiles, TILES_SIZE);
    }

private:
    struct Key { const void *graph, *view, *light, *plane_data, *extra; std::array<double, 16> to_shadow; std::array<double, 3> plane_origin; std::array<float, 4> sphere; int32_t kind, planes; float radius; uint32_t flags; };
    static_assert(sizeof(Key) == 40 + 128 + 24 + 16 + 16); // No gaps: compared as bytes.
    static Key key(const CasterSort& s, const void* view) {
        return {s.graph, view, s.light, s.plane_data, s.extra, field<std::array<double, 16>>(s.to_shadow, 0), field<std::array<double, 3>>(s.plane_origin, 0), field<std::array<float, 4>>(s.sphere, 0),
            s.kind, s.planes, s.radius, uint32_t(s.direct) | uint32_t(s.heightfields) << 1};
    }
    struct Kept { Key key{}; std::array<uint8_t, LIST_SIZE> list{}; std::array<uint8_t, TILES_SIZE> tiles{}; };
    std::array<Kept, 32> m_kept{};
    size_t m_count{};
};

// ---- Lumen's light caches: one per eye instead of one per view ----
// UpdateRadianceCaches(graph, frame data, inputs, outputs, scene, family, all light changed, pass flags), up to its stack cookie.
// It traces light into probes placed in the world around the camera, for one or two caches of one view, and describes each
// result in a block that the view's later passes read. An inner view stands where its outer view stands and sees a part of
// what that one sees, so the outer view's probes could serve both. But the engine only fills the probes that the asking view
// needs, and finds those from its samples on the screen, which lie further apart in the outer view. Far away the inner view then
// asks for probes nobody filled and reads the memory of others: blocks in the wrong colour that flash along distant trees and
// houses. So it is off unless asked for, and each view has its own caches, as the engine means it.
inline constexpr std::array<int16_t, 139> LIGHT_CACHE_UPDATE{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xF8, 0x08, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xBC, 0x24, 0xE0, 0x08, 0x00, 0x00,
    0x66, 0x44, 0x0F, 0x29, 0xB4, 0x24, 0xD0, 0x08, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xAC, 0x24, 0xC0, 0x08, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0xA4, 0x24, 0xB0, 0x08,
    0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x9C, 0x24, 0xA0, 0x08, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x94, 0x24, 0x90, 0x08, 0x00, 0x00, 0x66, 0x44, 0x0F, 0x29, 0x8C, 0x24,
    0x80, 0x08, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x84, 0x24, 0x70, 0x08, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0x60, 0x08, 0x00, 0x00, 0x66, 0x0F, 0x29, 0xB4, 0x24, 0x50, 0x08,
    0x00, 0x00, 0x4C, 0x89, 0x8C, 0x24, 0xB8, 0x00, 0x00, 0x00, 0x4D, 0x89, 0xC6, 0x48, 0x89, 0x94, 0x24, 0xD8, 0x00, 0x00, 0x00, 0x49, 0x89, 0xCC, 0x48, 0x8B, 0x05};
inline constexpr size_t CACHE_INPUTS_HEAP = 0x280, CACHE_INPUTS_NUM = 0x290, CACHE_INPUT_SIZE = 0xA0, CACHE_INPUT_VIEW = 0x58; // TArrays with room for four inside.
inline constexpr size_t CACHE_OUTPUTS_HEAP = 0x40, CACHE_OUTPUTS_NUM = 0x48, CACHE_BLOCK_SIZE = 0x168, VIEW_LOCATION = 0xBF0;
inline std::optional<size_t> find_light_cache_update(std::span<const uint8_t> code) {
    const auto found = find_only(code, LIGHT_CACHE_UPDATE);
    if (!found) { return std::nullopt; }
    // mov r15,[rbx+rdi+58h] and the two array reads must be where the code below expects them.
    const auto body = code.subspan(*found, std::min<size_t>(0x200, code.size() - *found));
    const auto has = [&](std::initializer_list<uint8_t> bytes) { return std::search(body.begin(), body.end(), bytes.begin(), bytes.end()) != body.end(); };
    return has({0x49, 0x63, 0xB6, 0x90, 0x02, 0x00, 0x00}) && has({0x49, 0x8B, 0x9E, 0x80, 0x02, 0x00, 0x00}) && has({0x4C, 0x8B, 0x7C, 0x3B, 0x58}) &&
        has({0x48, 0x8B, 0x41, 0x40}) ? found : std::nullopt;
}
// ---- Cheaper indirect light for the outer views ----
// RenderLumenFinalGather(renderer, result, graph, textures, frame data, channels, view, ...) sets up one view's indirect light.
// While it does, Lumen::UseMeshSDFTracing decides whether rays near a surface are tested against every object's own distance
// field or only against the one of the whole scene, which is coarser and cheaper.
inline constexpr std::array<int16_t, 102> FINAL_GATHER{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xF0, 0x01, 0x00, 0x00, 0x4D, 0x89, 0xCF, 0x4C, 0x89, 0xC7, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCB,
    0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0xE8, 0x01, 0x00, 0x00, 0x8B, 0x05, -1, -1, -1, -1, 0x83, 0xF8, 0xFF, 0x0F, 0x84, -1, -1, -1, -1,
    0x48, 0x8B, 0x94, 0x24, 0x88, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x8C, 0x24, 0x80, 0x02, 0x00, 0x00, 0x3B, 0x87, 0x38, 0x01, 0x00, 0x00, 0x0F, 0x8D, -1, -1, -1, -1,
    0x4C, 0x8B, 0x87, 0x30, 0x01, 0x00, 0x00, 0x48, 0x98, 0x4D, 0x8B, 0x14};
inline constexpr std::array<int16_t, 27> OBJECT_TRACING{ // xor eax,eax; cmp [wanted],0; je; cmp [allowed],0; jne; ret; mov al,[rcx+19h]; and al,4; shr al,2; jmp
    0x31, 0xC0, 0x83, 0x3D, -1, -1, -1, -1, 0x00, 0x74, 0x09, 0x83, 0x3D, -1, -1, -1, -1, 0x00, 0x75, 0x01, 0xC3, 0x8A, 0x41, 0x19, 0x24, 0x04, 0xC0};
struct FinalGather { size_t gather{}; int64_t object_tracing{}; }; // The second is the switch itself, outside the code but relative to it.
inline std::optional<FinalGather> find_final_gather(std::span<const uint8_t> code) {
    const auto gather = find_only(code, FINAL_GATHER), test = find_only(code, OBJECT_TRACING);
    if (!gather || !test) { return std::nullopt; }
    return FinalGather{*gather, int64_t(*test) + 9 + field<int32_t>(code.data() + *test, 4)};
}
// Indirect light is worked out at one probe per 32 x 32 pixels as drawn (16 at higher settings). In a view drawn at a third of
// its size that is 96 x 96 pixels of the picture: light and soft shadows turn blotchy, crawl, and differ between the eyes.
// The only place that reads the spacing: mov eax,[spacing]; mov r8d,1; sbb r8d,-1; cdq; idiv r8d; clamped to 4..64.
inline constexpr std::array<int16_t, 35> PROBE_SPACING{
    0x8B, 0x05, -1, -1, -1, -1, 0x41, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x41, 0x83, 0xD8, 0xFF, 0x99, 0x41, 0xF7, 0xF8, 0x83, 0xF8, 0x40, 0xBA, 0x40, 0x00, 0x00, 0x00, 0x0F, 0x4C, 0xD0, 0x83, 0xFA, 0x05, 0xBB};
inline std::optional<int64_t> find_probe_spacing(std::span<const uint8_t> code) { // The setting itself, relative to the code.
    const auto found = find_only(code, PROBE_SPACING);
    return found ? std::optional{int64_t(*found) + 6 + field<int32_t>(code.data() + *found, 2)} : std::nullopt;
}
// The game's spacing, made smaller as the outer view is drawn smaller than the sharp one, to 32, 16 or 8.
inline int32_t outer_probe_spacing(int32_t games, float outer_share, float games_share) {
    if (!(outer_share > 0 && games_share > 0 && outer_share < games_share) || games <= 8 || games > 64) { return games; }
    const float even = float(games) * outer_share / games_share; // As close in the picture as in the sharp area.
    return std::min(games, even >= 32 ? 32 : even >= 16 ? 16 : 8);
}
inline bool is_outer_quad_view(const void* view) {
    if (!has_quad_views(view) || field<int32_t>(view, VIEW_STEREO_PASS) != 1) { return false; }
    const auto index = field<int32_t>(view, VIEW_PRIMARY_INDEX);
    return index >= 0 && index < family_view_count(view) && !(family_view_count(view) == 3 && index == 2) && field<void* const*>(field<const void*>(view, VIEW_FAMILY), FAMILY_VIEWS)[index] == view;
}

// ---- Nanite's material lists ----
// The engine shades Nanite geometry with one compute step per material, for every material of the world and once per view,
// in sight or not: 1,740 of 4,170 compute steps a frame in the test house. It can leave out materials no view's frustum
// holds (r.Nanite.MaterialVisibility), but reads that switch only at start: each object must have been listed with it on.
// FNaniteVisibility::BeginVisibilityQuery(lists, allocator, scene, frustums, raster, shading, prerequisite) starts the search.
inline constexpr std::array<int16_t, 61> MATERIAL_QUERY{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x44, 0x24, 0x50,
    0xF6, 0x81, 0xA9, 0x01, 0x00, 0x00, 0x01, 0x74, 0x36, 0x4C, 0x89, 0xCB, 0x31, 0xF6, 0x41, 0x83, 0x79, 0x08, 0x00, 0x74, 0x09, 0x83, 0x3D, -1, -1, -1, -1, 0x00, 0x75, 0x25};
struct MaterialQuery { size_t begin{}; int64_t wanted{}; }; // The second is the switch, relative to the code.
inline std::optional<MaterialQuery> find_material_query(std::span<const uint8_t> code) {
    const auto begin = find_only(code, MATERIAL_QUERY);
    if (!begin) { return std::nullopt; }
    return MaterialQuery{*begin, int64_t(*begin) + 59 + field<int32_t>(code.data() + *begin, 54)};
}

// What the outer view's update described, kept until its inner view has taken it. Render thread only.
class LightCaches {
public:
    // True if this update is an inner view's and its outer view's caches now stand in for all it asked for.
    bool reuse(const void* graph, const void* inputs, void* outputs) {
        const auto count = this->count(inputs, outputs);
        std::array<Kept*, MAX> found{};
        for (int i = 0; i < count; ++i) {
            const auto* const view = this->view(inputs, i);
            const auto* const outer = outer_view_of(view);
            if (outer == nullptr || std::memcmp(static_cast<const uint8_t*>(outer) + VIEW_LOCATION, static_cast<const uint8_t*>(view) + VIEW_LOCATION, 3 * sizeof(double)) != 0) { return false; }
            const auto kind = this->kind(view, outputs, i);
            const auto kept = std::find_if(m_kept.begin(), m_kept.end(), [&](const Kept& k) { return k.graph == graph && k.view == outer && k.kind == kind; });
            if (kept == m_kept.end()) { return false; }
            found[i] = &*kept;
        }
        for (int i = 0; i < count; ++i) {
            std::memcpy(output(outputs, i)[1], found[i]->block.data(), CACHE_BLOCK_SIZE);
            found[i]->graph = nullptr; // Once only: the next frame's may look the same but is another.
        }
        return count > 0;
    }
    // After the game's own update.
    void keep(const void* graph, const void* inputs, void* outputs) {
        for (int i = 0, count = this->count(inputs, outputs); i < count; ++i) {
            const auto* const view = this->view(inputs, i);
            if (!has_quad_views(view) || field<int32_t>(view, VIEW_STEREO_PASS) != 1) { continue; }
            const auto kind = this->kind(view, outputs, i);
            auto place = std::find_if(m_kept.begin(), m_kept.end(), [&](const Kept& k) { return k.view == view && k.kind == kind; });
            if (place == m_kept.end()) { place = m_kept.begin() + (m_next++ % m_kept.size()); }
            place->graph = graph; place->view = view; place->kind = kind;
            std::memcpy(place->block.data(), output(outputs, i)[1], CACHE_BLOCK_SIZE);
        }
    }

private:
    static constexpr int MAX = 4;
    struct Kept { const void* graph{}; const void* view{}; ptrdiff_t kind{}; std::array<uint8_t, CACHE_BLOCK_SIZE> block{}; };
    static int count(const void* inputs, const void* outputs) {
        const auto n = field<int32_t>(inputs, CACHE_INPUTS_NUM);
        return n > 0 && n <= MAX && n == field<int32_t>(outputs, CACHE_OUTPUTS_NUM) ? n : 0;
    }
    static const void* view(const void* inputs, int i) {
        const auto* const heap = field<const uint8_t*>(inputs, CACHE_INPUTS_HEAP);
        return field<const void*>((heap != nullptr ? heap : static_cast<const uint8_t*>(inputs)) + i * CACHE_INPUT_SIZE, CACHE_INPUT_VIEW);
    }
    static void** output(void* outputs, int i) { // The cache's state, the block to fill.
        auto* const heap = field<uint8_t*>(outputs, CACHE_OUTPUTS_HEAP);
        return reinterpret_cast<void**>((heap != nullptr ? heap : static_cast<uint8_t*>(outputs)) + i * 0x10);
    }
    // Which of a view's caches it is: where it lies in the view's state.
    static ptrdiff_t kind(const void* view, void* outputs, int i) { return static_cast<const uint8_t*>(output(outputs, i)[0]) - field<const uint8_t*>(view, VIEW_STATE); }
    std::array<Kept, 8> m_kept{};
    size_t m_next{};
};

// CreateHairStrandsMacroGroups: how it walks View.HairStrandsMeshElements, and how it reads an instance's visibility.
inline constexpr std::array<int16_t, 48> HAIR_ELEMENTS{0x48, 0x8B, 0xBE, 0xF8, 0x35, 0x00, 0x00, 0x48, 0xC1, 0xE0, 0x03, 0x4C, 0x8D, 0x24, 0x40, 0x48, 0x8B, 0x0F, 0xE8, -1, -1, -1, -1, 0x84, 0xC0, 0x74, -1, 0x48, 0x8B, 0x07, 0x48, 0x8B, 0x88, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xC9, 0x48, 0x0F, 0x44, 0xC8, 0x4C, 0x8B, 0x69, 0x40};
inline constexpr std::array<int16_t, 22> HAIR_VISIBILITY{0x41, 0x8B, 0x44, 0x24, 0x10, 0x85, 0xC0, 0x78, -1, 0x41, 0x39, 0x46, 0x08, 0x7E, -1, 0x49, 0x8B, 0x0E, 0x80, 0x3C, 0x01, 0x02};
inline constexpr size_t VIEW_HAIR_ELEMENTS = 0x35F8, VIEW_HAIR_ELEMENT_COUNT = 0x3600, HAIR_ELEMENT_SIZE = 24;
inline constexpr size_t MESH_MORE_ELEMENTS = 0xB0, MESH_HAIR = 0x40, HAIR_INSTANCE_INDEX = 0x10;
inline constexpr uint8_t HAIR_IN_FIRST_VIEW = 1;         // EHairInstanceVisibilityType::StrandsPrimaryView
inline bool has_hair_elements(std::span<const uint8_t> code) { return find_only(code, HAIR_ELEMENTS) && find_only(code, HAIR_VISIBILITY); }
struct HairVisibility { const uint8_t* type{}; int32_t num{}; };
// The engine prepares a frame's hair for what the first view sees. Drawing any other hair reads tables that were never
// filled, so it is taken out of the other views. Returns how many were. (Hair only in shadows is added by the engine itself.)
inline int remove_unprepared_hair(uint8_t* views, int view_count, const HairVisibility* visibility) {
    int removed{};
    for (int v = 1; views != nullptr && v < view_count; ++v) {
        auto* const view = views + v * size_t(0xE4E0);
        auto* const elements = field<uint8_t*>(view, VIEW_HAIR_ELEMENTS);
        const auto count = field<int32_t>(view, VIEW_HAIR_ELEMENT_COUNT);
        int32_t kept{};
        for (int32_t i = 0; elements != nullptr && i < count; ++i) {
            const auto* const element = elements + i * HAIR_ELEMENT_SIZE;
            const auto* const mesh = field<const void*>(element, 0);
            const auto* const more = mesh != nullptr ? field<const void*>(mesh, MESH_MORE_ELEMENTS) : nullptr;
            const auto* const hair = mesh != nullptr ? field<const void*>(more != nullptr ? more : mesh, MESH_HAIR) : nullptr;
            const auto* const instance = hair != nullptr ? field<const void*>(hair, 0) : nullptr;
            const auto index = instance != nullptr ? field<int32_t>(instance, HAIR_INSTANCE_INDEX) : -1;
            if (visibility == nullptr || visibility->type == nullptr || index < 0 || index >= visibility->num || visibility->type[index] != HAIR_IN_FIRST_VIEW) { continue; }
            if (kept != i) { std::memcpy(elements + kept * HAIR_ELEMENT_SIZE, element, HAIR_ELEMENT_SIZE); }
            ++kept;
        }
        if (elements != nullptr && kept < count) {
            std::memcpy(view + VIEW_HAIR_ELEMENT_COUNT, &kept, sizeof(kept));
            removed += count - kept;
        }
    }
    return removed;
}

inline constexpr size_t VIEW_BUFFER = 0x18, VIEW_FLAGS = 0xD1D8, VIEW_RECT = 0x2A50, VIEW_PARAMETERS = 0x2A68;
inline constexpr size_t VIEW_SKIP_SECONDARY = 0x1D05;    // bIsMobileMultiViewEnabled: a SECONDARY view's mesh passes are left out.
inline constexpr size_t VIEW_INSTANCED_BUFFER = 0x1D06;  // bShouldBindInstancedViewUB
inline constexpr size_t VIEW_MAIN_DRAWS = 0x4BDC;        // ParallelMeshDrawCommandPasses[BasePass].MaxNumDraws
inline constexpr uint32_t VIEW_FLAG_NOTHING_VISIBLE = 2; // bHasNoVisiblePrimitive
inline constexpr uint32_t VIEW_FLAG_SECOND_DEPTH = 0x8000; // bUsesSecondStageDepthPass
inline constexpr size_t BUFFER_SIZE = 0x28, BUFFER_DEVICE = 0x30, BUFFER_CPU = 0xD0, BUFFER_GPU = 0xD8, BUFFER_OFFSET = 0xE0; // FD3D12UniformBuffer; the last three are its ResourceLocation
inline constexpr size_t DEVICE_ADAPTER = 0x10, ADAPTER_DRAW = 0x4B0, ADAPTER_DRAW_INDEXED = 0x4B8, ADAPTER_DRAW_MESH = 0x4D0;

// ---- Nanite: what all views see is found and drawn in one pass ----
// The engine can cull and draw several views together (r.Nanite.MultipleSceneViewsInOnePass), but only for instanced stereo,
// and it would then shade every view with the first one's camera. So only the culling and drawing are merged: RenderNanite is
// told to do one pass, and its result is handed to each view before depth, movement and shading, which stay per view.
// The five places in RenderNanite / the functions they call, and two functions of their own:
inline constexpr std::array<int16_t, 34> NANITE_ONE_PASS{
    0x4C, 0x89, 0xE6, 0x49, 0x8B, 0x0C, 0x24, 0xE8, -1, -1, -1, -1, 0x84, 0xC0, 0x0F, 0x84, -1, -1, -1, -1, 0xB0, 0x01, 0x89, 0x84, 0x24, 0x94, 0x00, 0x00, 0x00, 0xB8, 0x01, 0x00, 0x00, 0x00};
inline constexpr std::array<int16_t, 35> NANITE_PICTURE_SIZE{
    0x83, 0x78, 0x04, 0x00, 0x0F, 0x28, 0xF7, 0x74, 0x5C, 0x4C, 0x89, 0xE1, 0x48, 0x8D, 0x94, 0x24, 0x20, 0x06, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0xF3, 0x44, 0x0F, 0x2A, 0x9C, 0x24, 0x20, 0x06, 0x00, 0x00};
inline constexpr std::array<int16_t, 132> NANITE_CREATE{
    0x80, 0xBC, 0x24, 0x93, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x94, 0xC0, 0x49, 0x8D, 0x04, 0xC4, 0x48, 0x05, 0x18, 0xDB, 0x00, 0x00, 0x4C, 0x8B, 0xBC, 0x24, 0xB8, 0x00, 0x00, 0x00, 0x4D, 0x8B, 0x47, 0x08, 0x31, 0xC9, 0x48, 0x89, 0x4C, 0x24, 0x50, 0x48, 0x8D, 0x8C, 0x24, 0x88, 0x01, 0x00, 0x00, 0x48, 0x89, 0x4C, 0x24, 0x40, 0x48, 0x8D, 0x8C, 0x24, 0x98, 0x01, 0x00, 0x00, 0x48, 0x89, 0x4C, 0x24, 0x38, 0x48, 0x8D, 0x8C, 0x24, 0xF0, 0x01, 0x00, 0x00, 0x48, 0x89, 0x4C, 0x24, 0x30, 0x48, 0x8D, 0x8C, 0x24, 0xB0, 0x01, 0x00, 0x00, 0x48, 0x89, 0x4C, 0x24, 0x28, 0x48, 0x8B, 0x8C, 0x24, 0xE8, 0x00, 0x00, 0x00, 0x48, 0x89, 0x4C, 0x24, 0x20, 0x48, 0x89, 0x44, 0x24, 0x48, 0x48, 0x8D, 0xBC, 0x24, 0x20, 0x06, 0x00, 0x00, 0x48, 0x89, 0xF9, 0x48, 0x89, 0xEA, 0x4D, 0x89, 0xE1, 0xE8, -1, -1, -1, -1};
inline constexpr std::array<int16_t, 69> NANITE_EMIT{
    0x4C, 0x8B, 0x84, 0x24, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x89, 0x98, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x94, 0x24, 0xA8, 0x00, 0x00, 0x00, 0x4C, 0x03, 0x02, 0x48, 0x8B, 0x94, 0x24, 0xB8, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x52, 0x08, 0x48, 0x89, 0x44, 0x24, 0x30, 0x48, 0x89, 0x4C, 0x24, 0x28, 0x4C, 0x89, 0x6C, 0x24, 0x20, 0x48, 0x89, 0xE9, 0x44, 0x8B, 0x8C, 0x24, 0x94, 0x00, 0x00, 0x00, 0xE8, -1, -1, -1, -1};
inline constexpr std::array<int16_t, 120> BUILD_DEPTH_PYRAMID{
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xE8, 0x01, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x84, 0x24, 0xD0, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0xC0, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xB0, 0x01, 0x00, 0x00, 0x4C, 0x89, 0xCB, 0x49, 0x89, 0xD6, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0xA8, 0x01, 0x00, 0x00, 0x4C, 0x89, 0x84, 0x24, 0x38, 0x01, 0x00, 0x00, 0x41, 0x8B, 0x41, 0x08, 0x41, 0x2B, 0x01, 0xBF, 0x01, 0x00, 0x00, 0x00, 0x39, 0xF8, 0x83, 0xD0, 0xFF, 0x48, 0x89, 0xCE, 0x48, 0x8D, 0x04, 0x45, 0x01, 0x00, 0x00, 0x00, 0x48, 0x0F, 0xBD, 0xC0, 0xC4, 0xE2, 0x79, 0xF7, 0xC7, 0xD1, 0xE8, 0x39, 0xF8, 0x83, 0xD0, 0x00};
inline constexpr std::array<int16_t, 48> KEEP_TEXTURE{
    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x44, 0x24, 0x48, 0x48, 0x89, 0x54, 0x24, 0x38, 0x8A, 0x42, 0x24, 0xA8, 0x01, 0x74, 0x26, 0xBE, 0x18, 0x01, 0x00, 0x00, 0x48, 0x03, 0x74, 0x24, 0x38};
inline constexpr size_t VIEW_OLD_RECT = 0xD1F0, VIEW_OLD_PYRAMID = 0xDB18;       // PrevViewInfo.ViewRect, PrevViewInfo.HZB
inline constexpr size_t RASTER_RESULT_SIZE = 912, RASTER_RESULT_SHARED = 120, RASTER_RESULT_MASK = 96; // FRasterResults: all before its VisibilityQuery; ShadingMask
struct NaniteCode {
    size_t one_pass, one_pass_return, picture_size, picture_size_return, create, create_return, emit, emit_return, build_pyramid, keep_texture;
};
inline std::optional<NaniteCode> find_nanite_code(std::span<const uint8_t> code) {
    const auto one_pass = find_only(code, NANITE_ONE_PASS), size = find_only(code, NANITE_PICTURE_SIZE), create = find_only(code, NANITE_CREATE), emit = find_only(code, NANITE_EMIT);
    const auto build = find_only(code, BUILD_DEPTH_PYRAMID), keep = find_only(code, KEEP_TEXTURE);
    if (!one_pass || !size || !create || !emit || !build || !keep) { return std::nullopt; }
    // All in one function.
    if (*create < *size || *emit < *create || *one_pass < *emit || *one_pass - *size > 0x1800) { return std::nullopt; }
    const auto target = [&](size_t after) { return size_t(int64_t(after) + field<int32_t>(code.data(), after - 4)); };
    NaniteCode c{};
    c.one_pass_return = *one_pass + 12; c.picture_size_return = *size + 25;
    c.create_return = *create + NANITE_CREATE.size(); c.emit_return = *emit + NANITE_EMIT.size();
    c.one_pass = target(c.one_pass_return); c.picture_size = target(c.picture_size_return); c.create = target(c.create_return); c.emit = target(c.emit_return);
    c.build_pyramid = *build; c.keep_texture = *keep;
    for (const auto at : {c.one_pass, c.picture_size, c.create, c.emit}) { if (at >= code.size()) { return std::nullopt; } }
    return c;
}
// Nanite's materials: with "one pass" the engine starts them for the first view only, over the picture of all views together.
// Where the main pass (FDeferredShadingSceneRenderer::RenderBasePassInternal) and Nanite::DispatchBasePass ask for it; the
// second one first waits for the task that lists the materials, with the engine's own function for that.
inline constexpr std::array<int16_t, 45> MATERIALS_ASKED{0x48, 0x8B, 0x57, 0x18, 0x4C, 0x89, 0xF1, 0xE8, -1, -1, -1, -1, 0xE9, -1, -1, -1, -1, 0x4C, 0x89, 0xF9, 0xE8, -1, -1, -1, -1, 0x89, 0x84, 0x24, 0xDC, 0x00, 0x00, 0x00, 0xE9, -1, -1, -1, -1, 0x83, 0xBC, 0x24, 0xA8, 0x00, 0x00, 0x00, 0x00};
inline constexpr std::array<int16_t, 73> MATERIALS_SHADED{0x48, 0x8B, 0x4A, 0x48, 0x48, 0x85, 0xC9, 0x74, 0x05, 0xE8, -1, -1, -1, -1, 0x8B, 0x46, 0x04, 0x85, 0xC0, 0x0F, 0x84, -1, -1, -1, -1, 0x89, 0x84, 0x24, 0xEC, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x9C, 0x24, 0x48, 0x05, 0x00, 0x00, 0x48, 0x89, 0xB4, 0x24, 0xA8, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x76, 0x10, 0x48, 0x85, 0xF6, 0x0F, 0x85, -1, -1, -1, -1, 0x48, 0x89, 0xD9, 0xE8, -1, -1, -1, -1, 0x84, 0xC0, 0x0F, 0x85};
// Nanite::EmitDepthTargets clears each view's shading mask (which material each pixel has) here.
inline constexpr std::array<int16_t, 56> NANITE_CLEAR_MASK{0x49, 0xC7, 0x40, 0x28, 0x01, 0x00, 0x00, 0x00, 0x41, 0xC7, 0x40, 0x30, 0x01, 0x00, 0x00, 0x00, 0x48, 0x89, 0xF1, 0x48, 0x89, 0xDA, 0xE8, -1, -1, -1, -1, 0x45, 0x84, 0xF6, 0x0F, 0x85, -1, -1, -1, -1, 0x31, 0xFF, 0xBB, 0x02, 0x00, 0x00, 0x00, 0x48, 0x83, 0xBC, 0x24, -1, -1, -1, -1, 0x00, 0x40, 0x0F, 0x95, 0xC7};
struct MaterialPass { size_t asked_return{}, shaded_return{}, wait_for_task{}, clear{}, clear_return{}; };
inline std::optional<MaterialPass> find_material_pass(std::span<const uint8_t> code, size_t one_pass) {
    const auto asked = find_only(code, MATERIALS_ASKED), shaded = find_only(code, MATERIALS_SHADED), clear = find_only(code, NANITE_CLEAR_MASK);
    if (!asked || !shaded || !clear) { return std::nullopt; }
    const auto target = [&](size_t after) { return size_t(int64_t(after) + field<int32_t>(code.data(), after - 4)); };
    const MaterialPass found{*asked + 25, *shaded + 69, target(*shaded + 14), target(*clear + 27), *clear + 27};
    if (target(found.asked_return) != one_pass || target(found.shaded_return) != one_pass || found.wait_for_task >= code.size() || found.clear >= code.size()) { return std::nullopt; }
    return found;
}
// Did one Nanite pass draw all these views? Then their results (FRasterResults) name the same buffers.
inline bool one_raster_result(const void* results, int count) {
    const auto* const list = results != nullptr ? field<const uint8_t*>(results, 0) : nullptr;
    if (list == nullptr || field<int32_t>(results, 8) < count) { return false; }
    for (int i = 1; i < count; ++i) { if (std::memcmp(list, list + i * RASTER_RESULT_SIZE, RASTER_RESULT_SHARED) != 0) { return false; } }
    return true;
}
// Render thread only.
class NaniteMerge {
public:
    struct Rect { int32_t left, top, right, bottom; bool operator==(const Rect&) const = default; };
    // At RenderNanite's question whether to do one pass; `first` is its array's first view.
    bool begin(const void* first) {
        m_active = false;
        const auto count = first != nullptr ? family_view_count(first) : 0;
        if (count < 2 || count > 4) { return false; }
        const auto* const list = field<const void* const*>(field<const void*>(first, VIEW_FAMILY), FAMILY_VIEWS);
        m_same = m_count == count;
        Rect all{};
        for (int i = 0; i < count; ++i) {
            const auto* const view = static_cast<const uint8_t*>(first) + i * VIEW_SIZE;
            if (list == nullptr || list[i] != view || field<int32_t>(view, VIEW_STEREO_PASS) == 0 || (field<uint32_t>(view, VIEW_FLAGS) & VIEW_FLAG_NOTHING_VISIBLE) != 0) { return false; }
            const auto rect = field<Rect>(view, VIEW_RECT);
            const auto* const state = field<const void*>(view, VIEW_STATE);
            if (state == nullptr || rect.right <= rect.left || rect.bottom <= rect.top) { return false; }
            // Is the kept pyramid the one of these views' last picture?
            m_same = m_same && m_states[i] == state && m_rects[i] == field<Rect>(view, VIEW_OLD_RECT);
            m_states[i] = state; m_rects[i] = rect;
            all.right = std::max(all.right, rect.right); all.bottom = std::max(all.bottom, rect.bottom);
        }
        m_first = first; m_count = count; m_width = all.right; m_active = true;
        return true;
    }
    bool active() const { return m_active; }
    // The detail level comes from final width / drawn width, but one pass takes the width of all views together as drawn.
    int32_t picture_width(int32_t width) const {
        const auto own = m_rects[0].right - m_rects[0].left;
        return int32_t((int64_t(width) * m_width + own - 1) / own);
    }
    // The last picture's depth pyramid to test against: ours covers all views, the engine's (`own`) only the first. None: a cut.
    void** pyramid(void** own) { return own != nullptr && *own != nullptr && m_same && m_pyramid != nullptr ? &m_pyramid : own; }
    // `texture` is an IPooledRenderTarget: methods 6 and 7 add and drop a user.
    void keep(void* texture) {
        const auto call = [](void* object, int method) { (*static_cast<uint32_t (***)(void*)>(object))[method](object); };
        if (texture != nullptr) { call(texture, 6); }
        if (auto* const old = std::exchange(m_pyramid, texture); old != nullptr) { call(old, 7); }
    }
    // Hands the first view's result to all, and has each view's depth and movement written as without merging.
    template <class Emit> void finish(void* results, Emit&& emit) {
        m_active = false;
        auto* const first = static_cast<uint8_t*>(results);
        for (int i = 1; i < m_count; ++i) { std::memcpy(first + i * RASTER_RESULT_SIZE, first, RASTER_RESULT_SHARED); }
        for (int i = 0; i < m_count; ++i) { emit(static_cast<const uint8_t*>(m_first) + i * VIEW_SIZE, first + i * RASTER_RESULT_SIZE); }
    }

private:
    bool m_active{}, m_same{};
    int m_count{}, m_width{};
    const void* m_first{};
    std::array<const void*, 4> m_states{};
    std::array<Rect, 4> m_rects{};
    void* m_pyramid{};
};

// ---- Two eyes, no quad views: the left eye's draws made to cover both ----
// The engine can merge what two views see into the first one's draw lists (for instanced stereo, which the game was built
// without). LaunchVisibilityTasks(task data, prerequisites) sets that up when the views say so. They only say so during
// that call; the callback that receives the left view's objects is replaced by one that drops what came twice, which the
// engine's own does only while the views still say so.
inline constexpr std::array<int16_t, 71> LAUNCH_VISIBILITY{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x68, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0x50, 0x01, 0x00, 0x00, 0x48, 0x89, 0x94, 0x24, 0xB8, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0x48, 0x01, 0x00, 0x00, 0x8B, 0x51, 0x28, 0x85, 0xD2, 0x0F, 0x88, -1, -1, -1, -1, 0x49, 0x89, 0xCC, 0x48, 0x83, 0xC1, 0x48};
inline constexpr std::array<int16_t, 59> ADD_VISIBLE{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38, 0x0F, 0x29, 0x74, 0x24, 0x20, 0x48, 0x89, 0xD7, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xB0, 0x40, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x46, 0x10, 0x80, 0xB8, 0x04, 0x1D, 0x00, 0x00, 0x00, 0x0F, 0x85, -1, -1, -1, -1, 0x4C, 0x63, 0x7F, 0x08, 0x44, 0x3B, 0x7E, 0x74};
// FInstanceCullingManager::RegisterView(manager, view): the graphics card's culling of single instances, per view.
inline constexpr std::array<int16_t, 51> REGISTER_VIEW{0x41, 0x56, 0x56, 0x57, 0x53, 0xB8, 0xC8, 0x16, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x48, 0x29, 0xC4, 0x66, 0x0F, 0x29, 0xB4, 0x24, 0xB0, 0x16, 0x00, 0x00, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0xA8, 0x16, 0x00, 0x00, 0x80, 0x79, 0x60, 0x00, 0x0F, 0x84};
// FSceneRenderer::SetupMeshPass(renderer, view, stencil access, the view's commands, culling manager): starts the tasks that
// turn what a view sees into draws, for each kind of pass.
inline constexpr std::array<int16_t, 71> SETUP_LISTS{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x68, 0x05, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0x50, 0x05, 0x00, 0x00, 0x4D, 0x89, 0xCC, 0x44, 0x89, 0x84, 0x24, 0xA4, 0x00, 0x00, 0x00, 0x48, 0x89, 0xD3, 0x48, 0x89, 0xCF, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x31, 0xE0, 0x48, 0x89, 0x84, 0x24, 0x48, 0x05, 0x00, 0x00, 0x48, 0x8B, 0x41, 0x08, 0x8B, 0x48, 0x08, 0x31, 0xC0};
inline constexpr size_t LIST_NUM = 8, LIST_SIZE = 16, COMMANDS_REQUEST_COUNTS = 608, COMMANDS_REQUESTS = 760, COMMANDS_REQUEST_FLAGS = 1368;
inline constexpr size_t VIEW_DYNAMIC_COUNTS = 11208;
inline constexpr std::array<size_t, 2> SHARED_LISTS{0, 2}; // EMeshPass: DepthPass, BasePass.
// Empties a view's depth and main lists before they are set up. The engine then takes the empty ones for its own; the
// view's own counts must be put back after it with restore_dynamic_counts.
inline std::array<int32_t, 2> empty_shared_lists(void* view, void* commands) {
    std::array<int32_t, 2> counts{};
    for (size_t i = 0; i < SHARED_LISTS.size(); ++i) {
        const auto pass = SHARED_LISTS[i];
        set_field<int32_t>(commands, pass * LIST_SIZE + LIST_NUM, 0);
        set_field<int32_t>(commands, COMMANDS_REQUEST_COUNTS + pass * 4, 0);
        set_field<int32_t>(commands, COMMANDS_REQUESTS + pass * LIST_SIZE + LIST_NUM, 0);
        set_field<int32_t>(commands, COMMANDS_REQUEST_FLAGS + pass * LIST_SIZE + LIST_NUM, 0);
        counts[i] = field<int32_t>(view, VIEW_DYNAMIC_COUNTS + pass * 4);
        set_field<int32_t>(view, VIEW_DYNAMIC_COUNTS + pass * 4, 0);
    }
    return counts;
}
inline void restore_dynamic_counts(void* view, const std::array<int32_t, 2>& counts) {
    for (size_t i = 0; i < SHARED_LISTS.size(); ++i) { set_field<int32_t>(view, VIEW_DYNAMIC_COUNTS + SHARED_LISTS[i] * 4, counts[i]); }
}
inline constexpr size_t TASKS_VIEWS = 0x20, TASKS_VIEW_COUNT = 0x28, PACKET_VIEW = 0x18, VIEW_MERGED = 0x1D04;
inline constexpr size_t MANAGER_VIEWS = 80, CULL_VIEW_SIZE = 944, CULL_TO_VIEW = 128, CULL_TO_CLIP = 192, CULL_PROJECTION = 256;
inline constexpr size_t VIEW_TRANSLATION = 3056, VIEW_ORIGIN = 3080; // View.ViewMatrices, doubles.
struct TwoEyeCode { size_t launch{}, add_visible{}, callback_set{}, register_view{}, setup_lists{}; };
// callback_set: in LaunchVisibilityTasks, just after rcx was loaded with ADD_VISIBLE; [rsi] is the view it is for.
inline std::optional<TwoEyeCode> find_two_eye_code(std::span<const uint8_t> code) {
    const auto launch = find_only(code, LAUNCH_VISIBILITY), add = find_only(code, ADD_VISIBLE), reg = find_only(code, REGISTER_VIEW), setup = find_only(code, SETUP_LISTS);
    if (!launch || !add || !reg || !setup) { return std::nullopt; }
    std::optional<size_t> set{};
    for (size_t i = *launch, end = std::min(code.size() - 16, *launch + 12793); i < end; ++i) {
        int32_t to{};
        std::memcpy(&to, code.data() + i + 3, sizeof(to));
        if (code[i] != 0x48 || code[i + 1] != 0x8D || code[i + 2] != 0x0D || int64_t(i) + 7 + to != int64_t(*add)) { continue; }
        if (set) { return std::nullopt; }
        set = i + 7;
    }
    // mov [rsp+n],rcx: what the hook there replaces.
    if (!set || code[*set] != 0x48 || code[*set + 1] != 0x89 || code[*set + 2] != 0x8C || code[*set + 3] != 0x24) { return std::nullopt; }
    return TwoEyeCode{*launch, *add, *set, *reg, *setup};
}
// The engine's TArray<int32> of objects.
struct ObjectList { int32_t* data{}; int32_t num{}, max{}; };
// What the left list has already received this frame. Called by one task at a time, as the engine's own.
class SeenObjects {
public:
    void reset() { std::fill(m_bits.begin(), m_bits.end(), 0); m_calls = 0; m_kept = 0; m_dropped = 0; }
    void filter(ObjectList& list) {
        int32_t kept{};
        for (int32_t i = 0; i < list.num; ++i) {
            const auto object = uint32_t(list.data[i]);
            if (object / 64 >= m_bits.size()) { m_bits.resize(object / 64 + 1024); }
            auto& word = m_bits[object / 64];
            const auto bit = 1ull << (object % 64);
            if ((word & bit) == 0) { word |= bit; list.data[kept++] = int32_t(object); }
        }
        m_kept += uint32_t(kept);
        m_dropped += uint32_t(list.num - kept);
        list.num = kept;
        ++m_calls;
    }
    // No calls: the engine took another way, and the left list does not cover the right eye.
    uint32_t calls() const { return m_calls; }
    uint32_t kept() const { return m_kept; }
    uint32_t dropped() const { return m_dropped; }
private:
    std::vector<uint64_t> m_bits{};
    std::atomic<uint32_t> m_calls{}, m_kept{}, m_dropped{};
};
// What holds both eyes' fields of view: seen from `back` centimetres behind the left eye, along its direction, between these
// slopes left/right and down/up. Row vectors, as the engine: v * M. Nothing if the eyes are not as expected.
using Matrix64 = std::array<std::array<double, 4>, 4>;
struct BothEyes { std::array<double, 2> low{}, high{}; double back{}; };
inline std::optional<BothEyes> both_eyes(const Matrix64& see, const Matrix64& lens, const Matrix64& other, const Matrix64& other_lens, const std::array<double, 3>& apart) {
    using Vector = std::array<double, 3>;
    for (const auto& l : {lens, other_lens}) {
        if (!(l[0][0] > 0.01 && l[1][1] > 0.01 && l[2][3] == 1.0 && l[3][3] == 0.0 && l[2][2] >= 0.0 && l[2][2] < 0.01 && l[3][2] > 0.0)) { return std::nullopt; }
    }
    Vector eye{};
    for (int c = 0; c < 3; ++c) { for (int r = 0; r < 3; ++r) { eye[c] += apart[r] * see[r][c]; } } // The right eye, as the left one sees it.
    if (!(std::hypot(eye[0], eye[1], eye[2]) < 50.0)) { return std::nullopt; } // Centimetres.
    BothEyes both{};
    auto& [low, high, back] = both;
    for (int axis = 0; axis < 2; ++axis) {
        low[axis] = (-1.0 - lens[2][axis]) / lens[axis][axis];
        high[axis] = (1.0 - lens[2][axis]) / lens[axis][axis];
    }
    for (int corner = 0; corner < 4; ++corner) {
        const Vector ray{((corner & 1 ? 1.0 : -1.0) - other_lens[2][0]) / other_lens[0][0], ((corner & 2 ? 1.0 : -1.0) - other_lens[2][1]) / other_lens[1][1], 1.0};
        Vector world{}, seen{};
        for (int r = 0; r < 3; ++r) { for (int c = 0; c < 3; ++c) { world[r] += ray[c] * other[r][c]; } }
        for (int c = 0; c < 3; ++c) { for (int r = 0; r < 3; ++r) { seen[c] += world[r] * see[r][c]; } }
        if (!(seen[2] > 0.1)) { return std::nullopt; }
        for (int axis = 0; axis < 2; ++axis) { low[axis] = std::min(low[axis], seen[axis] / seen[2]); high[axis] = std::max(high[axis], seen[axis] / seen[2]); }
    }
    for (int axis = 0; axis < 2; ++axis) {
        low[axis] -= 0.02; high[axis] += 0.02;
        if (!(low[axis] < -0.05 && high[axis] > 0.05)) { return std::nullopt; }
        back = std::max(back, eye[axis] / (eye[axis] < 0 ? low[axis] : high[axis]) - eye[2]);
    }
    back = std::max(back, -eye[2]) + 1.0;
    return both;
}
// Makes the left view's entry in the culling list cover both eyes: seen from a little behind the left eye, wide enough to
// hold both. False, and nothing changed, if the data is not as expected.
inline bool cover_both_eyes(uint8_t* left, const uint8_t* right, const void* left_view, const void* right_view) {
    using Matrix = std::array<std::array<float, 4>, 4>; // Row vectors, as the engine: v * M.
    using Vector = std::array<double, 3>;
    const auto see = field<Matrix>(left, CULL_TO_VIEW), other = field<Matrix>(right, CULL_TO_VIEW);
    const auto clip = field<Matrix>(left, CULL_TO_CLIP), lens = field<Matrix>(left, CULL_PROJECTION), other_lens = field<Matrix>(right, CULL_PROJECTION);
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum{};
            for (int k = 0; k < 4; ++k) { sum += see[r][k] * lens[k][c]; }
            if (!(std::fabs(sum - clip[r][c]) <= 0.001f * (1.0f + std::fabs(sum)))) { return false; }
        }
    }
    const auto from = field<Vector>(left_view, VIEW_ORIGIN), to = field<Vector>(right_view, VIEW_ORIGIN), moved = field<Vector>(left_view, VIEW_TRANSLATION);
    Vector apart{};
    for (int i = 0; i < 3; ++i) {
        if (!(std::fabs(from[i] + moved[i]) < 0.01)) { return false; }
        apart[i] = to[i] - from[i];
    }
    const auto exact = [](const Matrix& m) { Matrix64 o{}; for (int r = 0; r < 4; ++r) { for (int c = 0; c < 4; ++c) { o[r][c] = m[r][c]; } } return o; };
    const auto both = both_eyes(exact(see), exact(lens), exact(other), exact(other_lens), apart);
    if (!both) { return false; }
    const auto& [low, high, back] = *both;
    Matrix wide{}, result{}; // From the left eye's view to the wide clip space.
    for (int axis = 0; axis < 2; ++axis) {
        wide[axis][axis] = float(2.0 / (high[axis] - low[axis]));
        wide[2][axis] = float(-(high[axis] + low[axis]) / (high[axis] - low[axis]));
        wide[3][axis] = float(back * wide[2][axis]);
    }
    wide[2][3] = 1.0f;
    wide[3][3] = float(back);
    wide[3][2] = lens[3][2];
    for (int r = 0; r < 4; ++r) { for (int c = 0; c < 4; ++c) { for (int k = 0; k < 4; ++k) { result[r][c] += see[r][k] * wide[k][c]; } } }
    std::memcpy(left + CULL_TO_CLIP, &result, sizeof(result));
    return true;
}

// ---- The sun's shadow maps: one set for both eyes ----
// The engine draws the sun's shadows for every primary view, and both eyes are primary. It has a way to draw them for a left
// eye only and use them for a right one, so while they are set up the right view counts as secondary, and whoever asks whose
// shadows a view uses gets the first view. The engine then fits the shadows to the left eye alone; it is given a view that
// holds both.
inline constexpr size_t SUN_LENS = 3392, SUN_TO_VIEW = 3776, SUN_VIEW_SIZE = 7424; // View.ShadowViewMatrices, doubles; what the fitting reads.
// GetShadowSplitBoundsDepthRange(light, result, view, origin, near, far, cascade).
inline constexpr std::array<int16_t, 100> SUN_FIT{0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0x80, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xBC, 0x24, 0x70, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xB4, 0x24, 0x60, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xAC, 0x24, 0x50, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0xA4, 0x24, 0x40, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x9C, 0x24, 0x30, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x94, 0x24, 0x20, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x8C, 0x24, 0x10, 0x02, 0x00, 0x00, 0x44, 0x0F, 0x29, 0x84, 0x24, 0x00, 0x02, 0x00, 0x00, 0x0F, 0x29, 0xBC, 0x24, 0xF0, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xE0, 0x01};
// In AddViewDependentWholeSceneShadowsForView: the jump past a view that is not primary, r14; +13.
inline constexpr std::array<int16_t, 49> SUN_SKIP{0xF3, 0x0F, 0x11, 0x34, 0xB8, 0x41, 0x83, 0xBE, 0xE0, 0x16, 0x00, 0x00, 0x01, 0x0F, 0x87, -1, -1, -1, -1, 0x48, 0x8D, 0x47, 0x01, 0x49, 0x63, 0x8C, 0x24, 0xC8, 0x03, 0x00, 0x00, 0x48, 0x39, 0xC8, 0x0F, 0x8C, -1, -1, -1, -1, 0x49, 0x8B, 0x49, 0x28, 0xF3, 0x0F, 0x10, 0x41, 0x40};
// Two calls of IsASecondaryView(view) in the shadow setup, +6 and +14.
inline constexpr std::array<int16_t, 53> SUN_FADE{0x48, 0x8B, 0x08, 0x48, 0x01, 0xF1, 0xE8, -1, -1, -1, -1, 0x84, 0xC0, 0x74, 0x1E, 0x48, 0x8B, 0x84, 0x24, 0xA8, 0x2A, 0x00, 0x00, 0x48, 0x85, 0xC0, 0x48, 0x8D, 0x8C, 0x24, 0xA0, 0x2A, 0x00, 0x00, 0x48, 0x0F, 0x44, 0xC1, 0xF3, 0x0F, 0x11, 0x34, 0xB8, 0xEB, 0x15, 0x48, 0x8B, 0x84, 0x24, 0xF0, 0x00, 0x00, 0x00};
inline constexpr std::array<int16_t, 46> SUN_VISIBLE{0x4C, 0x89, 0xC1, 0x48, 0x89, 0xD7, 0x4C, 0x89, 0x84, 0x24, 0x08, 0x01, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x4C, 0x8B, 0x84, 0x24, 0x08, 0x01, 0x00, 0x00, 0x4C, 0x8B, 0x9C, 0x24, 0x88, 0x00, 0x00, 0x00, 0x48, 0x89, 0xFA, 0x84, 0xC0, 0x0F, 0x84, -1, -1, -1, -1};
// Calls of View.GetPrimaryView() that ask for the view a shadow was made for: distant shadows (+16, +10), the light grid (+27).
inline constexpr std::array<int16_t, 47> SUN_DISTANT_EARLY{0x4D, 0x8B, 0x6F, 0x38, 0x4C, 0x3B, 0x6C, 0x24, 0x50, 0x74, 0xB6, 0x48, 0x8B, 0x4C, 0x24, 0x50, 0xE8, -1, -1, -1, -1, 0x49, 0x39, 0xC5, 0x74, 0xA7, 0x49, 0x83, 0x7F, 0x38, 0x00, 0x75, 0xCF, 0xEB, 0x9E, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x8B, 0x4C, 0x24, 0x4C, 0x39, 0x88, 0x7C};
inline constexpr std::array<int16_t, 47> SUN_DISTANT{0x74, 0x9F, 0x4D, 0x39, 0xEF, 0x74, 0x9A, 0x4C, 0x89, 0xE9, 0xE8, -1, -1, -1, -1, 0x49, 0x39, 0xC7, 0x75, 0xD7, 0xEB, 0x8B, 0x8B, 0x44, 0x24, 0x54, 0x39, 0x87, 0x7C, 0x01, 0x00, 0x00, 0x74, 0x71, 0x48, 0x89, 0xFA, 0x8B, 0x44, 0x24, 0x54, 0x89, 0x87, 0x7C, 0x01, 0x00, 0x00};
inline constexpr std::array<int16_t, 46> SUN_LIGHT_GRID{0x4C, 0x8B, 0xBC, 0x24, 0x38, 0x01, 0x00, 0x00, 0x0F, 0x85, -1, -1, -1, -1, 0xE9, -1, -1, -1, -1, 0x48, 0x8B, 0x8C, 0x24, 0xE0, 0x00, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x48, 0x39, 0xC3, 0x0F, 0x85, -1, -1, -1, -1, 0xE9, -1, -1, -1, -1};
// The same, compiled into the virtual shadow maps' page marking; +20: rax is the view, rdx its primary view's index.
inline constexpr std::array<int16_t, 52> SUN_PAGES{0x48, 0x85, 0xC9, 0x74, 0x17, 0x8B, 0x90, 0xE8, 0x16, 0x00, 0x00, 0x85, 0xD2, 0x78, 0x0D, 0x39, 0x51, 0x10, 0x7E, 0x08, 0x48, 0x8B, 0x41, 0x08, 0x48, 0x8B, 0x04, 0xD0, 0x4B, 0x8B, 0x0C, 0x2C, 0x48, 0x39, 0x41, 0x28, 0x75, 0x3B, 0x8B, 0xA9, 0x50, 0x1B, 0x00, 0x00, 0x48, 0x63, 0x9C, 0x24, 0xE8, 0x00, 0x00, 0x00};
inline constexpr std::array<uint8_t, 11> IS_SECONDARY{0x83, 0xB9, 0xE0, 0x16, 0x00, 0x00, 0x02, 0x0F, 0x94, 0xC0, 0xC3};
inline constexpr std::array<uint8_t, 36> PRIMARY_VIEW{0x48, 0x89, 0xC8, 0x48, 0x8B, 0x49, 0x08, 0x48, 0x85, 0xC9, 0x74, 0x17, 0x8B, 0x90, 0xE8, 0x16, 0x00, 0x00, 0x85, 0xD2, 0x78, 0x0D, 0x39, 0x51, 0x10, 0x7E, 0x08, 0x48, 0x8B, 0x41, 0x08, 0x48, 0x8B, 0x04, 0xD0, 0xC3};
struct SunShadowCode { size_t fit{}, skip{}, is_secondary{}, primary_view{}, pages{}; std::array<size_t, 2> secondary_returns{}; std::array<size_t, 3> primary_returns{}; };
inline std::optional<SunShadowCode> find_sun_shadows(std::span<const uint8_t> code) {
    const auto fit = find_only(code, SUN_FIT), skip = find_only(code, SUN_SKIP), fade = find_only(code, SUN_FADE), visible = find_only(code, SUN_VISIBLE);
    const auto early = find_only(code, SUN_DISTANT_EARLY), distant = find_only(code, SUN_DISTANT), grid = find_only(code, SUN_LIGHT_GRID), pages = find_only(code, SUN_PAGES);
    if (!fit || !skip || !fade || !visible || !early || !distant || !grid || !pages) { return std::nullopt; }
    const auto target = [&](size_t call) { int32_t to{}; std::memcpy(&to, code.data() + call + 1, sizeof(to)); return int64_t(call) + 5 + to; };
    const auto is = [&](int64_t at, std::span<const uint8_t> bytes) { return at >= 0 && at + int64_t(bytes.size()) <= int64_t(code.size()) && std::equal(bytes.begin(), bytes.end(), code.begin() + at); };
    const std::array<size_t, 2> secondary{*fade + 6, *visible + 14};
    const std::array<size_t, 3> primary{*early + 16, *distant + 10, *grid + 27};
    SunShadowCode found{*fit, *skip + 13, size_t(target(secondary[0])), size_t(target(primary[0])), *pages + 20};
    for (size_t i = 0; i < secondary.size(); ++i) { if (target(secondary[i]) != int64_t(found.is_secondary) || !is(target(secondary[i]), IS_SECONDARY)) { return std::nullopt; } found.secondary_returns[i] = secondary[i] + 5; }
    for (size_t i = 0; i < primary.size(); ++i) { if (target(primary[i]) != int64_t(found.primary_view) || !is(target(primary[i]), PRIMARY_VIEW)) { return std::nullopt; } found.primary_returns[i] = primary[i] + 5; }
    return found;
}
// A copy of as much of the left view as the fitting reads, holding both eyes. `origin` and the distances are moved to match.
struct SunView {
    alignas(16) std::array<uint8_t, SUN_VIEW_SIZE> view{};
    std::array<double, 3> origin{};
    float back{};
    bool make(const void* left, const void* right) {
        const auto see = field<Matrix64>(left, SUN_TO_VIEW);
        std::array<double, 3> apart{};
        origin = field<std::array<double, 3>>(left, VIEW_ORIGIN);
        const auto to = field<std::array<double, 3>>(right, VIEW_ORIGIN);
        for (int i = 0; i < 3; ++i) { apart[i] = to[i] - origin[i]; }
        auto lens = field<Matrix64>(left, SUN_LENS);
        const auto both = both_eyes(see, lens, field<Matrix64>(right, SUN_TO_VIEW), field<Matrix64>(right, SUN_LENS), apart);
        if (!both) { return false; }
        for (int axis = 0; axis < 2; ++axis) {
            lens[axis][axis] = 2.0 / (both->high[axis] - both->low[axis]);
            lens[2][axis] = -(both->high[axis] + both->low[axis]) / (both->high[axis] - both->low[axis]);
        }
        back = float(both->back);
        for (int i = 0; i < 3; ++i) { origin[i] -= see[i][2] * back; }
        std::memcpy(view.data(), left, view.size());
        std::memcpy(view.data() + SUN_LENS, &lens, sizeof(lens));
        return true;
    }
};

struct ViewArray { uint8_t* data{}; int32_t num{}; };
struct ViewRect { int32_t left{}, top{}, right{}, bottom{}; };
enum class Pass : uint8_t { DEPTH, SECOND_DEPTH, MAIN };
struct PassGroup { int count{}; std::array<const void*, 4> cameras{}; std::array<ViewRect, 4> rects{}; Pass pass{}; }; // The view that is drawn comes first.

// ---- Effects of a camera's lens ----
// Dark corners, coloured edges and flares are made around the middle of each view. An inner view would have its own, moving
// with the eyes. All four views go without. The offsets are those of FinalPostProcessSettings in a view, read by the tonemapper.
inline constexpr std::array<size_t, 3> VIEW_LENS_EFFECTS{0x2578, 0x211C, 0x24D0}; // Vignette, scene fringe, lens flares.
inline int remove_lens_effects(const ViewArray* views) {
    if (views == nullptr || views->data == nullptr || (views->num != 4 && !(views->num == family_view_count(views->data) && one_eye_views(views->data)))) { return 0; }
    int removed{};
    for (int i = 0; i < views->num; ++i) {
        for (const auto offset : VIEW_LENS_EFFECTS) {
            auto* const view = views->data + i * VIEW_SIZE;
            // Anything that is not a plausible strength is not ours to touch.
            if (const auto value = field<float>(view, offset); value > 0 && value <= 100) { set_field(view, offset, 0.0f); ++removed; }
        }
    }
    return removed;
}

// ---- Local exposure and the light's screen traces ----
// The engine lifts shadows and dims highlights by the brightness around each pixel. "Around" is a cell of 64 x 64 pixels of a
// halved picture, and an inner view has two to three times the pixels per degree: its cells were that much smaller, and the
// same wall came out at another brightness. AddPostProcessingPasses(graph, view, index, ...) can halve the picture once or
// twice more (r.PostProcessing.QuarterResolutionDownsample = 1 or 2), which brings the cells to about the same size.
//
// Screen traces look indirect light up in the view's own last picture. What lies outside it is not found, so light changed
// with the view: glass walls went dark inside the sharp area. Inner views go without and take that light from the scene. Outer
// ones keep them: their rays are tested against the coarse scene only, and without screen traces walls get black dots.
//
// The places are the game's own, asked from its FPostProcessSettings type (it differs from the engine's); the lens effects
// above confirm them.
inline constexpr size_t VIEW_EXPOSURE_BLUR = 0x2398, VIEW_LIGHT_SCREEN_TRACES = 0x2228; // Percent of the picture; bit 0.
inline constexpr std::array<int16_t, 34> POST_PROCESSING{ // Eight pushes, mov eax,1698h; call; sub rsp,rax; movaps [rsp+1680h],xmm10
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0xB8, 0x98, 0x16, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x48, 0x29, 0xC4, 0x44, 0x0F, 0x29, 0x94, 0x24, 0x80, 0x16, 0x00, 0x00};
inline constexpr std::array<int16_t, 34> PICTURE_HALVINGS{ // mov rax,[setting]; cmp byte [rsp+12D0h],0; je; mov rcx,[other]; cmp [rcx+4],0; setne r12b
    0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x80, 0xBC, 0x24, 0xD0, 0x12, 0x00, 0x00, 0x00, 0x0F, 0x84, -1, -1, -1, -1, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x83, 0x79, 0x04, 0x00, 0x41, 0x0F};
struct PostProcessing { size_t function{}; int64_t halvings{}; }; // The second is a pointer to the setting's two values (game thread's, render thread's), relative to the code.
inline std::optional<PostProcessing> find_post_processing(std::span<const uint8_t> code) {
    const auto function = find_only(code, POST_PROCESSING), read = find_only(code, PICTURE_HALVINGS);
    if (!function || !read || *read < *function || *read - *function > 0xA56E) { return std::nullopt; }
    return PostProcessing{*function, int64_t(*read) + 7 + field<int32_t>(code.data() + *read, 3)};
}
// How often to halve an inner view's picture beyond the first time, when it has so many times the pixels per degree of an outer one.
inline int extra_halvings(float denser) { return denser >= 2.4f ? 2 : denser >= 1.4f ? 1 : 0; }

// ---- The game's own full-screen effects ----
// A view carries the post-process materials it gets as a list of blocks: FBlendableEntry (weight, type name, size, padding),
// then an FPostProcessMaterialNode (material, whether it is dynamic, where in the chain, priority). The list is the last member
// of the view's settings; it is found by its shape, as nothing else there reads as such blocks from end to end.
inline constexpr size_t VIEW_MATERIALS_FROM = 0x2578, VIEW_MATERIALS_TO = 0x3400, POST_ENTRY = 20, POST_NODE = 24, POST_PLACE = 12;
inline constexpr int32_t POST_NOWHERE = 1000; // Not a place in the chain: the engine passes over it.
struct PostMaterial { void* material; int32_t* place; };
// Dark rings and a dark lower edge, drawn around the middle of each view: the sharp square would have its own.
inline bool shades_view_edges(std::string_view material) { return material.find("MI_PP_Crouch") != material.npos || material.find("MI_PP_VignetteDown") != material.npos; }
inline std::optional<std::vector<PostMaterial>> read_post_materials(uint8_t* data, size_t size) {
    std::vector<PostMaterial> out{};
    for (size_t at = 0; at < size;) {
        if (at + POST_ENTRY > size) { return std::nullopt; }
        const auto weight = field<float>(data, at);
        const auto length = field<uint32_t>(data, at + 12), padding = field<uint32_t>(data, at + 16);
        if (!(weight >= 0 && weight <= 1) || length == 0 || length > 4096 || padding > 16 || at + POST_ENTRY + padding + length > size) { return std::nullopt; }
        auto* const node = data + at + POST_ENTRY + padding;
        if (length == POST_NODE) { out.push_back({field<void*>(node, 0), reinterpret_cast<int32_t*>(node + POST_PLACE)}); }
        at += POST_ENTRY + padding + length;
    }
    return out;
}
// readable(address, size): asked only until the list's place is known.
template <class Readable> std::optional<size_t> find_post_materials(const void* view, Readable&& readable) {
    for (size_t at = VIEW_MATERIALS_FROM; at < VIEW_MATERIALS_TO; at += 8) {
        auto* const data = field<uint8_t*>(view, at);
        const auto num = field<int32_t>(view, at + 8), room = field<int32_t>(view, at + 12);
        if (data == nullptr || (uintptr_t(data) & 7) != 0 || num < int32_t(POST_ENTRY + POST_NODE) || num > 1 << 16 || room < num || room > 1 << 20 || !readable(data, size_t(num))) { continue; }
        if (const auto list = read_post_materials(data, size_t(num)); list && !list->empty() && readable((*list)[0].material, 64)) { return at; }
    }
    return std::nullopt;
}

// The command signatures of the engine's indirect draws, reached from any uniform buffer. All or none.
inline std::array<void*, 3> draw_signatures(const void* buffer) {
    const auto* device = field<const void*>(buffer, BUFFER_DEVICE);
    const auto* adapter = device != nullptr ? field<const void*>(device, DEVICE_ADAPTER) : nullptr;
    if (adapter == nullptr) { return {}; }
    const std::array<void*, 3> out{field<void*>(adapter, ADAPTER_DRAW), field<void*>(adapter, ADAPTER_DRAW_INDEXED), field<void*>(adapter, ADAPTER_DRAW_MESH)};
    return out[0] != nullptr && out[1] != nullptr ? out : std::array<void*, 3>{};
}

// Has the engine draw a pass for the outer views only, with cameras marked so that each draw also reaches the inner
// view (PairedDraws.hpp). One object per hooked function. Render thread only.
//
// The main pass shares everything but the camera. That is right for all of the game's 5,277 main pass pixel shaders except
// those of water, which has its own pass: they read the shared decal textures and the exposure buffer, not the light grid.
// The sky is drawn in the same function with textures made per view, so the engine keeps drawing it for every view: it has
// one colour target, the main pass at least five.
class PairedPass {
public:
    enum class Result { NOT_OURS, REFUSED, PAIRED };
    // create(view, parameters): the engine's function. mark(group, size): the address that marks the first view's camera, or 0.
    // draw(): the engine's pass. both_eyes: the first view's draws cover the other eye too. Of two views the second is then
    // the right eye; four views become one group, or, if that cannot be, one group per eye.
    template <class Create, class Mark, class Draw>
    Result run(const ViewArray* views, Pass pass, Create&& create, Mark&& mark, Draw&& draw, bool both_eyes = false) {
        const int count = views != nullptr && views->data != nullptr ? views->num : 0;
        const bool eyes = both_eyes && count == 2;
        m_joined = false;
        if (count != 4 && !eyes && !((count == 2 || count == 3) && count == family_view_count(views->data) && one_eye_views(views->data))) { draw(); return Result::NOT_OURS; }
        uint8_t* view[4]{};
        for (int i = 0; i < count; ++i) {
            view[i] = views->data + i * VIEW_SIZE;
            if (field<int32_t>(view[i], VIEW_STEREO_PASS) != (eyes ? 1 : 1 + (i & 1))) { draw(); return Result::NOT_OURS; }
        }
        auto& kept = m_kept[m_next++ % m_kept.size()];
        std::array<void*, 2> own{};
        const auto try_group = [&](int first, int size, Kept& old) { return share(view + first, size, pass, old, own[first / 2], create, mark); };
        if (count == 4 && both_eyes) { m_joined = try_group(0, 4, kept[0]); }
        std::array<bool, 4> left_out{};
        if (m_joined) { left_out = {false, true, true, true}; }
        else { for (int first = 0; first + 1 < count; first += 2) { left_out[first + 1] = try_group(first, 2, kept[first / 2]); } }
        // The other views of a group are left out. A primary view (the right eye's) the engine leaves out only when it sees nothing.
        const auto primary = [&](int i) { return field<int32_t>(view[i], VIEW_STEREO_PASS) == 1; };
        bool any{};
        for (int i = 0; i < count; ++i) {
            if (!left_out[i]) { continue; }
            any = true;
            // Main pass: no draws, but the pass itself stays, and with it the sky and Nanite's share. Not put back: the
            // engine reads the count again when it gets to the pass.
            if (pass == Pass::MAIN) { set_field<int32_t>(view[i], VIEW_MAIN_DRAWS, 0); }
            else if (primary(i)) { set_field(view[i], VIEW_FLAGS, field<uint32_t>(view[i], VIEW_FLAGS) | VIEW_FLAG_NOTHING_VISIBLE); }
            else { set_field<uint8_t>(view[i], VIEW_SKIP_SECONDARY, 1); }
        }
        draw();
        for (int i = 0; i < count; ++i) {
            if (left_out[i] && pass != Pass::MAIN) {
                if (primary(i)) { set_field(view[i], VIEW_FLAGS, field<uint32_t>(view[i], VIEW_FLAGS) & ~VIEW_FLAG_NOTHING_VISIBLE); }
                else { set_field<uint8_t>(view[i], VIEW_SKIP_SECONDARY, 0); }
            }
            if (i % 2 == 0 && own[i / 2] != nullptr) { set_field(view[i], VIEW_BUFFER, own[i / 2]); }
        }
        return any ? Result::PAIRED : Result::REFUSED;
    }
    // Did the last pass reach all four views with one group?
    bool joined() const { return m_joined; }
    // A pass that could not be paired is drawn by every view for itself, and the next one tries again. Only when it never
    // works is the engine's data not laid out as expected.
    static constexpr uint32_t GIVE_UP = 120;
    bool broken() const { return m_failures >= GIVE_UP; }
    struct Seen { const void *copy{}, *original{}, *inner{}, *camera{}; uint64_t copy_gpu{}, original_gpu{}, inner_gpu{}; uint32_t size{}, inner_size{}; };
    std::optional<Seen> take_failure() { return std::exchange(m_failed, std::nullopt); }

private:
    struct Kept { void* buffer{}; uint64_t address{}; };
    // Gives the first of `size` views a marked camera. `own`: the buffer to give back to it afterwards. False: nothing changed.
    template <class Create, class Mark> bool share(uint8_t* const* view, int size, Pass pass, Kept& old, void*& own, Create&& create, Mark&& mark) {
        auto* const outer = view[0];
        const auto flags = field<uint32_t>(outer, VIEW_FLAGS);
        // The other views must not lose a pass that the first one does not draw.
        if (broken() || field<uint8_t>(outer, VIEW_INSTANCED_BUFFER) != 0 || (flags & VIEW_FLAG_NOTHING_VISIBLE) != 0 ||
            (pass == Pass::SECOND_DEPTH && (flags & VIEW_FLAG_SECOND_DEPTH) == 0) || (pass == Pass::MAIN && field<int32_t>(outer, VIEW_MAIN_DRAWS) <= 0)) { return false; }
        PassGroup group{size, {}, {}, pass};
        const auto width = [](const ViewRect& r) { return r.right - r.left; };
        const auto height = [](const ViewRect& r) { return r.bottom - r.top; };
        for (int i = 0; i < size; ++i) {
            const bool other_eye = i > 0 && field<int32_t>(view[i], VIEW_STEREO_PASS) == 1;
            const auto& rect = group.rects[i] = field<ViewRect>(view[i], VIEW_RECT);
            const auto* const buffer = field<const void*>(view[i], VIEW_BUFFER);
            if (width(rect) <= 0 || height(rect) <= 0 || buffer == nullptr) { return false; }
            if (i > 0 && field<uint8_t>(view[i], VIEW_SKIP_SECONDARY) != 0) { return false; }
            if (other_eye && ((field<uint32_t>(view[i], VIEW_FLAGS) & VIEW_FLAG_NOTHING_VISIBLE) != 0 || width(rect) != width(group.rects[0]) || height(rect) != height(group.rects[0]))) { return false; }
            group.cameras[i] = field<const void*>(buffer, BUFFER_CPU);
        }
        auto* const original = field<void*>(outer, VIEW_BUFFER);
        auto* const inner_buffer = field<void*>(view[1], VIEW_BUFFER);
        auto* const parameters = field<void*>(outer, VIEW_PARAMETERS);
        if (parameters == nullptr) { return false; }

        // A second buffer object for this pass, made to point at the marked memory. The engine lets go of what it
        // replaces, so an old one, long finished with, goes in first, pointing at its own memory again.
        if (old.buffer != nullptr) { set_field(old.buffer, BUFFER_GPU, old.address); }
        set_field(outer, VIEW_BUFFER, std::exchange(old.buffer, nullptr));
        create(outer, parameters);
        auto* const copy = field<void*>(outer, VIEW_BUFFER);
        const auto bytes = field<uint32_t>(original, BUFFER_SIZE);
        m_last = {copy, original, inner_buffer, group.cameras[0], copy != nullptr ? field<uint64_t>(copy, BUFFER_GPU) : 0, field<uint64_t>(original, BUFFER_GPU), field<uint64_t>(inner_buffer, BUFFER_GPU), bytes, field<uint32_t>(inner_buffer, BUFFER_SIZE)};
        uint64_t marked{};
        if (copy != nullptr && copy != original) {
            old = {copy, field<uint64_t>(copy, BUFFER_GPU)};
            bool good = bytes != 0 && bytes <= 65536 && bytes == field<uint32_t>(copy, BUFFER_SIZE) && address(copy) && address(original) && group.cameras[0] != nullptr;
            for (int i = 1; i < size; ++i) {
                const auto* const buffer = field<const void*>(view[i], VIEW_BUFFER);
                good = good && bytes == field<uint32_t>(buffer, BUFFER_SIZE) && address(buffer) && group.cameras[i] != nullptr;
            }
            if (good) { marked = mark(group, bytes); }
        }
        if (marked == 0) {
            ++m_failures;
            m_failed = m_last;
            set_field(outer, VIEW_BUFFER, original);
            return false;
        }
        set_field(copy, BUFFER_GPU, marked);
        m_failures = 0;
        own = original;
        return true;
    }
    // The memory a buffer lies in starts at a multiple of 64 KB, so its address and its offset must agree.
    static bool address(const void* buffer) {
        const auto gpu = field<uint64_t>(buffer, BUFFER_GPU), offset = field<uint64_t>(buffer, BUFFER_OFFSET);
        return gpu > offset && gpu % 256 == 0 && (gpu - offset) % 65536 == 0;
    }
    std::array<std::array<Kept, 2>, 8> m_kept{};
    uint32_t m_next{};
    uint32_t m_failures{};
    bool m_joined{};
    Seen m_last{};
    std::optional<Seen> m_failed{};
};
} // namespace uevr::quad_views::stalker2
