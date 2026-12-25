#pragma once
// When the game's rain picture (RainPicture.hpp) would come out the same as last time, and where its code is. No game needed, for the tests.
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <optional>
#include <span>

namespace uevr::quad_views {
struct RainPicturePlace {
    double x{}, y{};
    bool operator==(const RainPicturePlace&) const = default;

    // The game's own reckoning, in its own steps of single and double precision: ahead of the camera, snapped to the picture's points.
    static RainPicturePlace of(const double* position, const double* rotation, int32_t point_cm, int32_t points) {
        constexpr auto radians = std::numbers::pi / 180.0;
        const auto size = float(point_cm), share = 1.0f / size, half = float(points / 2);
        const auto level = std::cos(std::fmod(rotation[0], 360.0) * radians), yaw = std::fmod(rotation[1], 360.0) * radians;
        const auto east = float(std::sin(yaw) * level), north = float(std::cos(yaw) * level);
        const auto snap = [&](double at, float ahead) { return std::floor(at * double(share) + double((ahead * 0.85f) * half)) * double(size); };
        return {snap(position[0], north), snap(position[1], east)};
    }

    // The size of one point is not kept with the picture, but its share of half the picture's width is.
    static int32_t point_cm(float share_of_half, int32_t points) {
        if (!(share_of_half > 0.0f) || points <= 0) { return 0; }
        const auto exact = 2.0 / (double(points) * double(share_of_half)), whole = std::round(exact);
        return whole >= 1.0 && whole < 100000.0 && std::abs(exact - whole) < 0.01 ? int32_t(whole) : 0;
    }

    // Its beginning, "is there a texture?", the size of a point as a whole number, and the texture's width.
    static std::optional<size_t> find(std::span<const uint8_t> code) {
        constexpr std::array<uint8_t, 19> START{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xE8, 0x01, 0, 0};
        constexpr std::array<uint8_t, 5> TEXTURE{0x48, 0x83, 0x78, 0x48, 0x00};
        constexpr std::array<uint8_t, 9> POINT{0xF3, 0x44, 0x0F, 0x2A, 0x9E, 0xA8, 0, 0, 0};
        constexpr std::array<uint8_t, 7> WIDTH{0x44, 0x8B, 0xA0, 0x38, 0x01, 0, 0};
        std::optional<size_t> found{};
        for (size_t i = 0; i + 0x12A <= code.size(); ++i) {
            const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, START[0], code.size() - 0x129 - i));
            if (hit == nullptr) { break; }
            i = size_t(hit - code.data());
            if (std::memcmp(hit, START.data(), START.size()) != 0 || std::memcmp(hit + 0xBA, TEXTURE.data(), TEXTURE.size()) != 0 ||
                std::memcmp(hit + 0xDE, POINT.data(), POINT.size()) != 0 || std::memcmp(hit + 0x123, WIDTH.data(), WIDTH.size()) != 0) { continue; }
            if (found) { return std::nullopt; } // Two: do not guess.
            found = i;
        }
        return found;
    }
};
} // namespace uevr::quad_views
