#pragma once
// The camera's matrices, worked out once and used again while the camera is the same (VisibleCheck.hpp), and where the game asks
// for them. No game needed, for the tests.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace uevr::quad_views {
class SameCamera {
public:
    static constexpr size_t ANSWER = 344; // The engine's FSceneViewProjectionData: place, turn, projection, two rectangles.
    static constexpr size_t MATRICES = 288; // The part made of doubles.

    struct Asked { // Everything the answer comes from.
        const void *player{}, *window{}, *controller{}, *camera{};
        std::array<int32_t, 2> size{};
        std::array<double, 4> part{};        // Of the window.
        std::array<uint8_t, 96> view{};      // Place, rotation, field of view and what follows, as they lie in memory.
        bool operator==(const Asked&) const = default;
    };

    void new_frame() { m_filled = false; }

    // The answer to the same question, or nothing.
    std::optional<uint8_t> find(const Asked& asked, void* answer) const {
        if (!m_filled || !(asked == m_asked)) { return std::nullopt; }
        std::memcpy(answer, m_answer.data(), ANSWER);
        return m_result;
    }

    void keep(const Asked& asked, const void* answer, uint8_t result) {
        m_asked = asked; m_result = result; m_filled = true;
        std::memcpy(m_answer.data(), answer, ANSWER);
    }

    // The largest difference between two answers' numbers; the rectangles have to be equal.
    static double difference(const void* a, const void* b) {
        std::array<double, MATRICES / 8> x{}, y{};
        std::memcpy(x.data(), a, MATRICES); std::memcpy(y.data(), b, MATRICES);
        double most = std::memcmp(static_cast<const uint8_t*>(a) + MATRICES, static_cast<const uint8_t*>(b) + MATRICES, ANSWER - MATRICES) == 0 ? 0.0 : 1e9;
        for (size_t i = 0; i < x.size(); ++i) {
            if (i == 3) { continue; } // Between the place and the first matrix: unused.
            if (std::memcmp(&x[i], &y[i], 8) != 0) { const auto d = std::abs(x[i] - y[i]); most = d == d ? std::max(most, d) : 1e9; }
        }
        return most;
    }

    // mov rax,[rcx] / mov rdx,WINDOW / mov r9d,-1 / call [rax+378h]: gives the place of the call, six bytes long.
    struct Calls { size_t visible{}, on_screen{}; }; // "Can the player see it" (the window is in r15), "where on the screen is it" (rbx).
    static std::optional<Calls> find_calls(std::span<const uint8_t> code) {
        const auto visible = find_call(code, {0x4C, 0x89, 0xFA}), on_screen = find_call(code, {0x48, 0x89, 0xDA});
        return visible && on_screen ? std::optional<Calls>{{*visible, *on_screen}} : std::nullopt;
    }

    // A call to `target`, and a nop, for the six bytes at `call`.
    static std::optional<std::array<uint8_t, 6>> call_to(uintptr_t call, uintptr_t target) {
        const auto jump = int64_t(target) - int64_t(call + 5);
        if (jump != int32_t(jump)) { return std::nullopt; }
        std::array<uint8_t, 6> bytes{0xE8, 0, 0, 0, 0, 0x90};
        const auto near_jump = int32_t(jump);
        std::memcpy(&bytes[1], &near_jump, 4);
        return bytes;
    }

private:
    static std::optional<size_t> find_call(std::span<const uint8_t> code, std::array<uint8_t, 3> window) {
        const std::array<uint8_t, 22> call{0x48, 0x8B, 0x01, window[0], window[1], window[2], 0x41, 0xB9, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x90, 0x78, 0x03, 0, 0, 0x66, 0x44, 0x0F, 0x28};
        std::optional<size_t> found{};
        for (size_t i = 0; i + call.size() <= code.size(); ++i) {
            const auto* hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, call[0], code.size() - i - call.size() + 1));
            if (hit == nullptr) { break; }
            i = size_t(hit - code.data());
            if (std::memcmp(hit, call.data(), call.size()) != 0) { continue; }
            if (found) { return std::nullopt; } // Two: do not guess.
            found = i + 12;
        }
        return found;
    }

    Asked m_asked{};
    alignas(16) std::array<uint8_t, ANSWER> m_answer{};
    uint8_t m_result{};
    bool m_filled{};
};
} // namespace uevr::quad_views
