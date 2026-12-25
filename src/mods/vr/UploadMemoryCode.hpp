#pragma once
// Finds where the game says how long empty upload blocks are kept (UploadMemory.hpp). Only searching, so that the tests can run it
// on the game's file.
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace uevr::quad_views {
struct UploadMemoryCode {
    static constexpr uint32_t GAME_FRAMES = 20, KEEP_FRAMES = 0x7FFFFFFF;
    static constexpr uint64_t LOW = 1536ull << 20, ENOUGH = 3072ull << 20; // Free memory: below the first, as the game does; above the second, kept.

    // FD3D12UploadHeapAllocator::CleanUpAllocations(FrameLag), up to its first call.
    static constexpr std::array<uint8_t, 18> CLEAN_UP{0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF, 0x48, 0x83, 0xC1, 0x20, 0xE8};

    // Where the 20 is: `mov edx,20 / call` of that function, once a frame. Only when both are there exactly once.
    static std::optional<size_t> find(std::span<const uint8_t> code) {
        std::optional<size_t> function{}, found{};
        for (size_t i = 0; i + 64 <= code.size(); ++i) {
            const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, CLEAN_UP[0], code.size() - 63 - i));
            if (hit == nullptr) { break; }
            i = size_t(hit - code.data());
            // Then the big blocks: lea rbx,[rdi+0C0h], their lock, and lea rcx,[rdi+0E8h].
            constexpr std::array<uint8_t, 7> LOCK{0x48, 0x8D, 0x9F, 0xC0, 0, 0, 0}, BIG{0x48, 0x8D, 0x8F, 0xE8, 0, 0, 0};
            if (std::memcmp(hit, CLEAN_UP.data(), CLEAN_UP.size()) != 0 || std::memcmp(hit + 22, LOCK.data(), LOCK.size()) != 0 || std::memcmp(hit + 38, BIG.data(), BIG.size()) != 0) { continue; }
            if (function) { return std::nullopt; }
            function = i;
        }
        if (!function) { return std::nullopt; }
        for (size_t i = 0; i + 10 <= code.size(); ++i) {
            const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, 0xBA, code.size() - 9 - i));
            if (hit == nullptr) { break; }
            i = size_t(hit - code.data());
            uint32_t frames{};
            int32_t jump{};
            std::memcpy(&frames, hit + 1, sizeof(frames));
            std::memcpy(&jump, hit + 6, sizeof(jump));
            if (hit[5] != 0xE8 || int64_t(i) + 10 + jump != int64_t(*function) || (frames != GAME_FRAMES && frames != KEEP_FRAMES)) { continue; }
            if (found) { return std::nullopt; }
            found = i + 1;
        }
        return found;
    }

    static uint32_t frames_for(uint64_t free_bytes, uint32_t now) {
        return free_bytes < LOW ? GAME_FRAMES : free_bytes > ENOUGH ? KEEP_FRAMES : now;
    }
};
} // namespace uevr::quad_views
