#pragma once

#include <array>
#include <cmath>
#include <cstddef>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

// Tells a controller that is held from one that lies still.
namespace vrmod {
class ControllerMovement {
public:
    static constexpr float min_distance = 0.003f; // metres
    static constexpr float min_angle = 0.5f;      // degrees

    // True when the controller moved since the last pose that counted as a movement. The first pose never counts.
    bool update(size_t hand, const glm::vec3& position, const glm::quat& rotation) {
        const auto length = glm::length(rotation);

        if (hand >= m_poses.size() || !std::isfinite(position.x + position.y + position.z) || !std::isfinite(length) || length < 0.5f) {
            return false;
        }

        auto& last = m_poses[hand];
        const auto normalized = rotation / length;
        static const auto min_dot = std::cos(glm::radians(min_angle) * 0.5f);

        if (last.valid && glm::distance(position, last.position) < min_distance &&
            std::abs(glm::dot(normalized, last.rotation)) > min_dot)
        {
            return false;
        }

        const auto moved = last.valid;
        last = {position, normalized, true};
        return moved;
    }

private:
    struct Pose {
        glm::vec3 position{};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        bool valid{};
    };

    std::array<Pose, 2> m_poses{};
};
}
