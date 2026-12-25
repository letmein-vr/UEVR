#pragma once
// When the game's spare memory has to go back to Windows (SpareMemory.hpp), and where the code for it is. No game needed, for the tests.
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace uevr::quad_views {
struct SpareMemoryRule {
    // Bytes still free, of the memory itself and of what Windows may promise in all (with its page file). With less than this the game
    // gives back what it can, as made.
    static constexpr uint64_t FREE = 3ull << 30, PROMISED = 4ull << 30;
    static constexpr bool plenty(uint64_t free, uint64_t promised) { return free >= FREE && promised >= PROMISED; }

    // The engine's "trim": its beginning, and its end, which jumps to the allocator's own trim (its table's entry 0x70).
    static std::optional<size_t> find(std::span<const uint8_t> code) {
        constexpr std::array<uint8_t, 17> START{0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x89, 0xCB, 0x48, 0x83, 0x3D};
        constexpr std::array<uint8_t, 24> END{0x48, 0x8B, 0x01, 0x48, 0x8B, 0x40, 0x70, 0x89, 0xDA, 0x48, 0x83, 0xC4, 0x28, 0x5B, 0x5D, 0x5F, 0x5E, 0x41, 0x5E, 0x41, 0x5F, 0x48, 0xFF, 0xE0};
        constexpr size_t END_AT = 0x9F, SIZE = END_AT + END.size();
        std::optional<size_t> found{};
        for (size_t i = 0; i + SIZE <= code.size(); ++i) {
            const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, START[0], code.size() - SIZE + 1 - i));
            if (hit == nullptr) { break; }
            i = size_t(hit - code.data());
            if (std::memcmp(hit, START.data(), START.size()) != 0 || std::memcmp(hit + END_AT, END.data(), END.size()) != 0) { continue; }
            if (found) { return std::nullopt; } // Two: do not guess.
            found = i;
        }
        return found;
    }
};
} // namespace uevr::quad_views
