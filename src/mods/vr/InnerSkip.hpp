#pragma once
// Leaves objects out of the inner views' depth and main draws that lie wholly outside both of them. The outer views' draw
// lists stand in for all four views (PairedDraws.hpp), and most of what they hold is not in the small inner ones, yet the
// card worked through every triangle of it twice more.
//
// When the engine has sorted a list it merges equal neighbours into single draws (SetupDrawCommands). Here each object's
// bounds are tested first, and a draw is marked if none of its objects can be seen by an inner view. The mark travels in the
// draw's own numbers and is taken off again in the command list hooks, for every list and pass.
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "Stalker2QuadCode.hpp"

namespace uevr::quad_views {
// The mark: an odd offset for draws whose numbers lie in a buffer (offsets are multiples of four), else an instance count
// moved to a range of its own. Small on purpose: were it ever not taken off, that draw would be slow, not endless.
namespace draw_mark {
inline constexpr uint32_t COUNT = 0x5A00, MOST = 255;
inline bool take_off_count(uint32_t& count) {
    if (count <= COUNT || count > COUNT + MOST) { return false; }
    count -= COUNT;
    return true;
}
inline bool take_off_offset(uint64_t& offset) {
    const bool marked = (offset & 1) != 0;
    offset &= ~1ull;
    return marked;
}
} // namespace draw_mark

namespace stalker2 {
// FInstanceCullingContext::SetupDrawCommands(context, commands, merge equal ones, scene, and three counts it fills in).
inline constexpr std::array<int16_t, 70> SETUP_DRAWS{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x98, 0x01, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0x80, 0x01, 0x00, 0x00,
    0x4C, 0x89, 0x4C, 0x24, 0x58, 0x49, 0x89, 0xD6, 0x49, 0x89, 0xCA, 0x48, 0x8B, 0xBC, 0x24, 0x10, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x9C, 0x24, 0x08, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x84, 0x24, 0x00, 0x02, 0x00, 0x00, 0x48, 0x89, 0x84, 0x24, 0x38, 0x01, 0x00, 0x00};
// The call of it in the task that sets up one kind of pass for one view. It shows where that task keeps everything.
inline constexpr std::array<int16_t, 64> SETUP_DRAWS_CALL{0x80, 0x7A, 0x17, 0x00, 0x74, 0x3B, 0x48, 0x8D, 0x8A, 0x40, 0x02, 0x00, 0x00, 0x48, 0x8D, 0x82, 0x34, 0x02, 0x00, 0x00, 0x4C, 0x8D, 0x82, 0x30, 0x02, 0x00, 0x00, 0x4C, 0x8D, 0x92, 0x38, 0x02,
    0x00, 0x00, 0x4C, 0x8B, 0x4A, 0x08, 0x48, 0x83, 0xC2, 0x58, 0x48, 0x89, 0x44, 0x24, 0x30, 0x4C, 0x89, 0x44, 0x24, 0x28, 0x4C, 0x89, 0x54, 0x24, 0x20, 0x41, 0xB0, 0x01, 0xE8, -1, -1, -1};
struct SetupDrawsCode { size_t function{}, returns_to{}; };
inline std::optional<SetupDrawsCode> find_setup_draws(std::span<const uint8_t> code) {
    const auto function = find_only(code, SETUP_DRAWS), call = find_only(code, SETUP_DRAWS_CALL);
    if (!function || !call || *call + 65 > code.size()) { return std::nullopt; }
    int32_t to{};
    std::memcpy(&to, code.data() + *call + 61, sizeof(to));
    if (int64_t(*call) + 65 + to != int64_t(*function)) { return std::nullopt; }
    return SetupDrawsCode{*function, *call + 65};
}
// The task's own memory, and in it the culling context.
inline constexpr size_t PASS_VIEW = 0, PASS_KIND = 22, PASS_BOUNDS = 544, PASS_CULLING = 576;
inline constexpr size_t CULLING_DRAWS = 160, CULLING_DRAW_COUNT = 168, CULLING_ONE_BUFFER = 301, DRAW_SIZE = 12;
// FVisibleMeshDrawCommand.
inline constexpr size_t COMMAND_SIZE = 72, COMMAND_OBJECT = 20, COMMAND_INSTANCES = 24, COMMAND_BUCKET = 32, COMMAND_CULLING = 56;
// FPrimitiveBounds: middle, half size (doubles), radius. In this game the scene keeps them in blocks of 1024: a list of
// pointers to blocks, each of which begins with the pointer to its entries.
inline constexpr size_t BOUNDS_SIZE = 72, BOUNDS_PER_BLOCK = 1024;
struct List { uint8_t* data{}; int32_t num{}, max{}; };

// What one view can see: the planes of its field of view through the eye point, facing outward.
class ViewCone {
public:
    bool make(const void* view) {
        const auto see = field<Matrix64>(view, SUN_TO_VIEW), lens = field<Matrix64>(view, SUN_LENS);
        m_eye = field<Vector>(view, VIEW_ORIGIN);
        if (!(lens[0][0] > 0.01 && lens[1][1] > 0.01 && lens[2][3] == 1.0 && lens[3][3] == 0.0)) { return false; }
        for (int i = 0; i < 3; ++i) {
            const double length = std::hypot(see[0][i], see[1][i], see[2][i]);
            if (!std::isfinite(m_eye[i]) || !(std::fabs(length - 1.0) < 0.001)) { return false; }
        }
        for (int axis = 0; axis < 2; ++axis) {
            const double low = (-1.0 - lens[2][axis]) / lens[axis][axis] - SLACK, high = (1.0 - lens[2][axis]) / lens[axis][axis] + SLACK;
            if (!(low < high)) { return false; }
            for (int side = 0; side < 2; ++side) {
                Vector n{};
                n[axis] = side == 0 ? 1.0 : -1.0;
                n[2] = side == 0 ? -high : low;
                const double length = std::hypot(n[0], n[1], n[2]);
                auto& plane = m_planes[axis * 2 + side];
                for (int r = 0; r < 3; ++r) { plane[r] = 0; for (int c = 0; c < 3; ++c) { plane[r] += see[r][c] * n[c] / length; } }
            }
        }
        for (int r = 0; r < 3; ++r) { m_planes[4][r] = -see[r][2]; } // Behind the eye.
        return true;
    }
    // Certainly nothing of the box is in view.
    bool misses(const std::array<double, 3>& middle, const std::array<double, 3>& half) const {
        for (const auto& p : m_planes) {
            double out{}, reach{};
            for (int i = 0; i < 3; ++i) { out += p[i] * (middle[i] - m_eye[i]); reach += std::fabs(p[i]) * half[i]; }
            if (out > reach + ROOM) { return true; }
        }
        return false;
    }
private:
    using Vector = std::array<double, 3>;
    static constexpr double SLACK = 0.02, ROOM = 20.0; // Slope, and centimetres.
    std::array<Vector, 5> m_planes{};
    Vector m_eye{};
};

class InnerSkip {
public:
    struct Counts { uint32_t objects{}, outside{}, draws{}, marked{}, refused{}; };
    // Before the engine merges: which commands are the same draw's as the one before, and which can be seen.
    // Nothing: this list is left alone.
    bool read(const void* pass, const List& commands, bool merge, const std::array<ViewCone, 2>& cones) {
        m_groups.clear();
        m_counts = {};
        const auto* const culling = static_cast<const uint8_t*>(pass) + PASS_CULLING;
        const auto* const bounds = field<const List*>(pass, PASS_BOUNDS);
        if (bounds == nullptr || bounds->data == nullptr || commands.data == nullptr || commands.num <= 0 || field<uint8_t>(culling, CULLING_ONE_BUFFER) != 0) { return false; }
        int32_t bucket{-1};
        uint8_t kind{};
        for (int32_t i = 0; i < commands.num; ++i) {
            const auto* const command = commands.data + size_t(i) * COMMAND_SIZE;
            const auto own = field<int32_t>(command, COMMAND_BUCKET);
            const auto own_kind = uint8_t(field<uint8_t>(command, COMMAND_CULLING) & 3);
            const bool seen = !outside(command, *bounds, cones);
            ++m_counts.objects;
            m_counts.outside += !seen;
            if (merge && bucket != -1 && own == bucket && own_kind == kind) { m_groups.back() |= uint8_t(seen); continue; }
            m_groups.push_back(uint8_t(seen));
            bucket = own;
            kind = own_kind;
        }
        return true;
    }
    // After it: marks the draws. False, and nothing marked, if the engine merged them in another way.
    bool mark(void* pass, const List& commands) {
        auto* const culling = static_cast<uint8_t*>(pass) + PASS_CULLING;
        auto* const draws = field<uint8_t*>(culling, CULLING_DRAWS);
        const auto count = field<int32_t>(culling, CULLING_DRAW_COUNT);
        m_counts.draws = uint32_t(m_groups.size());
        if (draws == nullptr || count != int32_t(m_groups.size()) || commands.num != count) { return false; }
        for (int32_t i = 0; i < count; ++i) {
            if (m_groups[i] != 0) { continue; }
            auto value = field<uint32_t>(draws, size_t(i) * DRAW_SIZE); // Lowest bit: from a buffer. The rest: its offset, or the instances.
            const auto number = value >> 1;
            if ((value & 1) != 0) {
                if ((number & 3) != 0) { ++m_counts.refused; continue; }
                value += 2;
            } else {
                if (number == 0 || number > draw_mark::MOST) { ++m_counts.refused; continue; }
                value += draw_mark::COUNT << 1;
            }
            set_field(draws, size_t(i) * DRAW_SIZE, value);
            ++m_counts.marked;
        }
        return true;
    }
    const Counts& counts() const { return m_counts; }
private:
    static bool outside(const uint8_t* command, const List& bounds, const std::array<ViewCone, 2>& cones) {
        const auto object = field<int32_t>(command, COMMAND_OBJECT);
        if (field<int32_t>(command, COMMAND_INSTANCES) < 0 || object < 0 || object / int32_t(BOUNDS_PER_BLOCK) >= bounds.num) { return false; } // Made for this frame only, or unknown.
        const auto* const block = field<const uint8_t* const*>(bounds.data, size_t(object) / BOUNDS_PER_BLOCK * 8);
        if (block == nullptr || *block == nullptr) { return false; }
        const auto* const b = *block + size_t(object) % BOUNDS_PER_BLOCK * BOUNDS_SIZE;
        const auto middle = field<std::array<double, 3>>(b, 0), half = field<std::array<double, 3>>(b, 24);
        const auto radius = field<double>(b, 48);
        if (!(radius > 0.0 && radius < 1e9)) { return false; }
        for (int i = 0; i < 3; ++i) { if (!std::isfinite(middle[i]) || !(half[i] >= 0.0 && half[i] <= radius * 1.01 + 1.0)) { return false; } }
        return cones[0].misses(middle, half) && cones[1].misses(middle, half);
    }
    std::vector<uint8_t> m_groups{}; // One for each draw: can any of it be seen?
    Counts m_counts{};
};
} // namespace stalker2
} // namespace uevr::quad_views
