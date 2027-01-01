#pragma once
// "Show FPS": UEVR's own counter. The game's ("stat fps") is a switch nobody can read back, and its text reaches the headset
// only where the game's UI does. This one is a small ImGui window in the corner of UEVR's own picture; with the menu closed
// that corner alone is shown in the headset, fixed to the view.
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>

#include <imgui.h>

namespace uevr {
class FpsCounter {
public:
    struct Area { int32_t x{}, y{}, width{}, height{}; }; // In pixels of UEVR's picture.
    struct Place { float right{}, up{}, ahead{}, width{}, height{}; }; // Metres from the eyes, of the middle.

    static constexpr float FONT_SIZE = 32.0f; // Of the font Framework::update_fonts makes for it.

    static FpsCounter& get() {
        static FpsCounter counter{};
        return counter;
    }

    // Whenever the headset was given a picture. Any thread.
    void note_picture() { m_pictures.fetch_add(1, std::memory_order_relaxed); }

    // Once per ImGui frame, on its thread.
    void draw(bool wanted, ImFont* font) {
        if (!wanted || font == nullptr || !font->IsLoaded()) {
            m_area.store(0, std::memory_order_release);
            m_drawn = 0;
            return;
        }

        measure(std::chrono::steady_clock::now(), m_drawn == 0);

        ImGui::PushFont(font);
        // The size stays the same whatever the numbers are, or the panel would twitch in the headset.
        const auto text = ImGui::CalcTextSize("000 fps  000.0 ms");
        const ImVec2 size{float(int(text.x) + 2 * PADDING), float(int(text.y) + PADDING)};
        ImGui::SetNextWindowPos(ImVec2{float(MARGIN), float(MARGIN)}, ImGuiCond_Always);
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.6f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{float(PADDING), PADDING / 2.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2{1.0f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4{0.0f, 0.0f, 0.0f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{1.0f, 1.0f, 1.0f, 1.0f});
        if (ImGui::Begin("UEVR FPS Counter", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus)) {
            ImGui::TextUnformatted(m_text.data());
        }
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(5);
        ImGui::PopFont();

        // Only once it has gone through: what the headset was given before may show something else there.
        if (m_drawn < FRAMES_AHEAD) { ++m_drawn; }
        m_area.store(pack({MARGIN, MARGIN, int32_t(size.x), int32_t(size.y)}) | (m_drawn == FRAMES_AHEAD ? READY : 0), std::memory_order_release);
    }

    // Is it drawn into UEVR's picture, so that the headset needs that picture? Any thread.
    bool on() const { return m_area.load(std::memory_order_acquire) != 0; }

    // The part of UEVR's picture to show, if it can be shown and lies inside one of that size.
    std::optional<Area> area(int32_t picture_width, int32_t picture_height) const {
        const auto packed = m_area.load(std::memory_order_acquire);
        if ((packed & READY) == 0) { return std::nullopt; }
        const Area area{int32_t(packed & 0x7FFF), int32_t(packed >> 15 & 0x7FFF), int32_t(packed >> 30 & 0x7FFF), int32_t(packed >> 45 & 0x7FFF)};
        if (area.x + area.width > picture_width || area.y + area.height > picture_height) { return std::nullopt; }
        return area;
    }

    // Up and to the left, where both eyes see it without it being in the way.
    static Place place(const Area& area) {
        constexpr float AHEAD = 1.5f, METRES_PER_PIXEL = 0.00105f;
        return {-0.36f, 0.36f, AHEAD, area.width * METRES_PER_PIXEL, area.height * METRES_PER_PIXEL};
    }

private:
    static constexpr int MARGIN = 8, PADDING = 12, FRAMES_AHEAD = 4;
    static constexpr uint64_t READY = 1ull << 63, PLACED = 1ull << 62;

    static uint64_t pack(const Area& a) { return PLACED | uint64_t(a.x) | uint64_t(a.y) << 15 | uint64_t(a.width) << 30 | uint64_t(a.height) << 45; }

    void measure(std::chrono::steady_clock::time_point now, bool start) {
        const auto pictures = m_pictures.load(std::memory_order_relaxed);
        if (!start) {
            const auto seconds = std::chrono::duration<double>(now - m_since).count();
            if (seconds < 0.5) { return; }
            if (const auto count = pictures - m_before; count > 0) {
                std::snprintf(m_text.data(), m_text.size(), "%3.0f fps  %5.1f ms", count / seconds, 1000.0 * seconds / count);
            } else {
                std::snprintf(m_text.data(), m_text.size(), "  0 fps");
            }
        } else {
            std::snprintf(m_text.data(), m_text.size(), "... fps");
        }
        m_since = now;
        m_before = pictures;
    }

    std::atomic<uint64_t> m_pictures{}, m_area{};
    // ImGui's thread only:
    std::chrono::steady_clock::time_point m_since{};
    uint64_t m_before{};
    int m_drawn{};
    std::array<char, 48> m_text{};
};
}
