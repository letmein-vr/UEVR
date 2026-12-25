#pragma once
// The game keeps a picture of what is under a roof, for the wet ground. It puts it together from stored tiles and hands it to the card
// anew every frame, in dry weather too. The picture is snapped to a grid ahead of the camera: while that place is the same, so is the
// picture. Then the frame's round is left out. Tiles that have just been loaded are noticed by doing it ten times a second anyway.
#include <atomic>

#include <safetyhook.hpp>
#include <spdlog/spdlog.h>

#include "RainPicturePlace.hpp"

namespace uevr::quad_views {
class RainPicture {
public:
    static void install(std::span<uint8_t> code) {
        if (const auto at = RainPicturePlace::find(code)) { s_hook = safetyhook::create_inline(reinterpret_cast<void*>(code.data() + *at), &run); }
        SPDLOG_INFO("[RainPicture] {}", s_hook ? "Only when it changes" : "Not found: left as the game does it");
    }

    static inline std::atomic<bool> g_skip{true}; // For tests: off is as without us.
    static inline std::atomic<bool> g_report{};

private:
    static void run(uint8_t* rain, const double* position, const double* rotation) { // On the game's main thread only.
        LARGE_INTEGER now{}, second{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&second);
        const auto texture = *reinterpret_cast<uint8_t* const*>(rain + 0x48);
        const auto points = texture != nullptr ? *reinterpret_cast<const int32_t*>(texture + 0x138) : 0;
        const auto size = RainPicturePlace::point_cm(*reinterpret_cast<const float*>(rain + 0xC0), points);
        const auto kept = [&] { return RainPicturePlace{*reinterpret_cast<const double*>(rain + 0xA0), *reinterpret_cast<const double*>(rain + 0xA8)}; };
        const auto expected = size != 0 ? RainPicturePlace::of(position, rotation, size, points) : RainPicturePlace{};
        const auto known = size != 0 && s_rain == rain && s_texture == texture && s_points == points && s_wrong < 20;
        if (known && g_skip.load(std::memory_order_relaxed) && kept() == expected && now.QuadPart - s_last < second.QuadPart / 10) { ++s_left_out; report(second); return; }
        s_hook.call<void>(rain, position, rotation);
        LARGE_INTEGER after{};
        QueryPerformanceCounter(&after);
        s_ticks += after.QuadPart - now.QuadPart;
        ++s_done;
        // The place just reckoned must be the one the game came to. If that fails again and again, this is not the code we know.
        if (known && kept() != expected) { ++s_wrong; ++s_wrong_all; } else if (known && s_wrong < 20) { s_wrong = 0; }
        s_rain = rain; s_texture = texture; s_points = points; s_last = now.QuadPart;
        report(second);
    }

    static void report(const LARGE_INTEGER& second) {
        if (!g_report.exchange(false)) { return; }
        const auto frames = double(s_done + s_left_out);
        SPDLOG_INFO("[RainPicture] {} done, {} left out, {} places not as reckoned; {:.3f} ms each, {:.3f} ms a frame", s_done, s_left_out, s_wrong_all,
            1000.0 * double(s_ticks) / double(second.QuadPart) / double((std::max)(s_done, uint64_t{1})), 1000.0 * double(s_ticks) / double(second.QuadPart) / frames);
        s_done = s_left_out = s_wrong_all = 0; s_ticks = 0;
    }

    static inline safetyhook::InlineHook s_hook{};
    static inline uint8_t* s_rain{};
    static inline uint8_t* s_texture{};
    static inline int32_t s_points{};
    static inline uint32_t s_wrong{};
    static inline int64_t s_last{}, s_ticks{};
    static inline uint64_t s_done{}, s_left_out{}, s_wrong_all{};
};
} // namespace uevr::quad_views
