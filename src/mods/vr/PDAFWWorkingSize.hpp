#pragma once

#include <cstddef>
#include <cstdint>

#include <windows.h>
#include <spdlog/spdlog.h>

// PDAFWPlugin allocates its working buffers for a frame of W x H as (W + 1) / rate x (H + 1) / rate. At the normal 1x1
// rate that makes them one pixel larger than the image, and every warp pass computes its positions with that size:
// depth and motion vectors drift away from the colour, by up to a pixel towards the right and the bottom. The pixels
// next to a hand or weapon then count as moving, which draws its outline a second time as a thin line beside it. The
// copies to and from those buffers are invalid as well (CopyResource between different sizes).
//
// With W - 1 and H - 1 stored in the plugin the working buffers get the size of the image; its eye buffers exist by then
// and keep theirs. Call right after InitFrameWarp: the next EvaluateFrameWarp creates the buffers again.
namespace vrmod {
inline bool fix_afw_working_size(uint32_t width, uint32_t height) {
    constexpr uint32_t PLUGIN_TIMESTAMP = 0x6a7d80d3;
    constexpr uint32_t PLUGIN_IMAGE_SIZE = 0xbc000;
    constexpr size_t FRAME_WARP = 0xa4200;
    constexpr size_t SIZE = 0x4f0;  // uint32_t width, height, working width, working height
    constexpr size_t DIRTY = 0x51d; // bool, create the working buffers again

    const auto base = (uint8_t*)GetModuleHandleW(L"PDAFWPlugin.dll");
    if (base == nullptr) {
        return false;
    }

    const auto nt = (const IMAGE_NT_HEADERS64*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != PLUGIN_TIMESTAMP || nt->OptionalHeader.SizeOfImage != PLUGIN_IMAGE_SIZE) {
        spdlog::warn("[AFW] Unknown PDAFWPlugin.dll version, its working buffer size is left alone");
        return false;
    }

    const auto size = (uint32_t*)(base + FRAME_WARP + SIZE);
    if (size[0] != width || size[1] != height || size[2] != width + 1 || size[3] != height + 1) {
        spdlog::warn("[AFW] Unexpected sizes in PDAFWPlugin ({}x{}, working {}x{}), left alone", size[0], size[1], size[2], size[3]);
        return false;
    }

    size[0] = width - 1;
    size[1] = height - 1;
    *(bool*)(base + FRAME_WARP + DIRTY) = true;

    spdlog::info("[AFW] Working buffers corrected from {}x{} to {}x{}", width + 1, height + 1, width, height);
    return true;
}
} // namespace vrmod
