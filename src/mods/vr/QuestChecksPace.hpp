#pragma once
// How many of the game's quest checks to do in a frame (QuestChecks.hpp), and where that code is. No game needed, for the tests.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace uevr::quad_views {
class QuestChecksPace {
public:
    static constexpr double ROUND_S = 1.0 / 30.0; // Each check comes round this often. A frame that takes as long does them all, as the game does.

    // The time for this frame's checks, in clock ticks: never more than the game gives (which may also mean "no limit", -1, or "none", 0).
    int64_t slice(int64_t game_gives) const {
        if (game_gives == 0 || m_slice <= 0.0) { return game_gives; }
        const auto ours = std::max<int64_t>(1, std::llround(m_slice));
        return game_gives < 0 ? ours : std::min(ours, game_gives);
    }

    // After them: so many of so many were done in so many ticks, and this long after the frame before.
    void done(int32_t items, uint32_t count, int64_t ticks, double since_s) {
        if (items <= 0 || since_s <= 0.0) { m_slice = 0.0; m_round = 0; m_round_s = 0.0; return; } // The next one starts as in the game.
        const auto share = std::clamp(since_s / ROUND_S, 0.0, 1.0);
        const auto wanted = std::ceil(items * share);
        if (share >= 1.0) {
            m_slice = 0.0;
        } else if (m_slice <= 0.0) { // Begin with what this frame's took.
            m_slice = count == 0 ? 0.0 : std::max(1.0, double(ticks) * wanted / count);
        } else {
            m_slice = std::max(1.0, m_slice * std::clamp(wanted / std::max(count, 1u), 0.8, 1.25));
        }
        m_round += count; m_round_s += since_s;
        if (m_round >= uint32_t(items)) { m_longest_s = std::max(m_longest_s, m_round_s); m_rounds++; m_round = 0; m_round_s = 0.0; }
    }

    double longest_round_s() const { return std::max(m_longest_s, m_round_s); }
    uint32_t rounds() const { return m_rounds; }
    void forget_rounds() { m_longest_s = 0.0; m_rounds = 0; }

    // The function that goes through the list: its beginning, the length of the list at +50h, "busy" at +70h, and the limit's -1.
    static std::optional<size_t> find(std::span<const uint8_t> code) {
        constexpr std::array<uint8_t, 19> START{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xE8, 0x01, 0, 0};
        constexpr std::array<uint8_t, 11> LIST{0x8B, 0x71, 0x50, 0xC6, 0x41, 0x70, 0x01, 0x85, 0xF6, 0x0F, 0x8E};
        constexpr std::array<uint8_t, 8> LIMIT{0x49, 0x8B, 0x45, 0x08, 0x48, 0x83, 0xF8, 0xFF};
        std::optional<size_t> found{};
        for (size_t i = 0; i + 0x84 <= code.size(); ++i) {
            const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, START[0], code.size() - 0x83 - i));
            if (hit == nullptr) { break; }
            i = size_t(hit - code.data());
            if (std::memcmp(hit, START.data(), START.size()) != 0 || std::memcmp(hit + 0x40, LIST.data(), LIST.size()) != 0 || std::memcmp(hit + 0x7A, LIMIT.data(), LIMIT.size()) != 0) { continue; }
            if (found) { return std::nullopt; } // Two: do not guess.
            found = i;
        }
        return found;
    }

private:
    double m_slice{}, m_round_s{}, m_longest_s{};
    uint32_t m_round{}, m_rounds{};
};
} // namespace uevr::quad_views
