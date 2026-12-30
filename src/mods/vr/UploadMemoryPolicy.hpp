#pragma once

#include <cstdint>

namespace vrmod::upload_memory {
// Frames an upload block must be unused before the game frees it.
constexpr uint32_t game_frames = 20;
constexpr uint32_t keep_frames = 0x7FFFFFFF;

constexpr uint64_t release_below = 1536ull * 1024 * 1024;
constexpr uint64_t keep_above = 3072ull * 1024 * 1024;

// Between the two limits nothing changes, so it does not switch back and forth.
constexpr uint32_t choose_frames(uint32_t current, uint64_t free_bytes, bool wanted) {
    if (!wanted || free_bytes < release_below) {
        return game_frames;
    }

    return free_bytes > keep_above ? keep_frames : current;
}
}
