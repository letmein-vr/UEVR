#pragma once

// Borderlands 4 HUD panels (Borderlands4.exe only).
//
// BL4's HUD is Coherent Prysm HTML drawn into the game UI, so individual elements do not exist as widgets. The profile
// Lua (scripts/bl4_vr_hud_panels.lua) names rectangles of the HUD; on each UI copy the backend copies them from the game
// UI texture into one atlas swapchain, shows each as its own OpenXR quad layer on a controller or the head, and clears
// the rectangles from the UI image after the desktop mirror drew it. Being compositor layers made from the same UI
// pixels, the panels look like the HUD (no game tonemapper). A rectangle is only cleared when its panel is submitted.
//
// The HUD is one flattened image, so item cards, markers etc. can overlap a rectangle. The element itself never reaches
// the rectangle's edge, so HUD pixels on that edge mean something else crosses it: for that frame the panel keeps its
// last clean image and the rectangle stays on the HUD untouched. This is decided on the GPU in the same frame (occlusion
// query + predication), with no readback or delay. Rectangles need a few clear pixels around their element.
//
// Lua drives it with uevr.params.vr.set_mod_value("BL4_HudPanels", "<value>") every few ticks (Borderlands 4 only),
// or with "UI_Panels" in any game (same format; BL4_HudPanels wins when both are active):
//   "0" = off, or "1;<panel>;<panel>..." with each panel
//   x,y,w,h,anchor,attach,loc_x,loc_y,loc_z,pitch,yaw,roll,width_cm,face_head[,latch]
//   x,y,w,h    HUD rectangle in pixels of the 2560x1600 reference layout, or fractions 0..1 of the UI texture (anchor 3)
//   anchor     0 = left edge, 1 = screen centre, 2 = right edge. The HUD scales with the UI height and stays attached
//              to its anchor and the bottom edge, so other UI sizes are derived from that.
//              3 = x,y,w,h are fractions of the UI texture's width / height (generic UI_Panels use)
//   attach     0 = left controller, 1 = right controller, 2 = head
//   loc        offset in the attach frame in cm: forward, right, up (controller aim pose / HMD)
//   pitch,yaw,roll  panel rotation in degrees, on top of the attach frame or of the face-the-head orientation
//   width_cm   panel width; the height follows the rectangle
//   face_head  1 = the panel always turns to face the HMD
//   latch      optional, default 0 = the panel follows its attach pose every frame. A value > 0 takes the attach pose
//              once (when the value changes) and keeps the panel at that place in the play space, e.g. a selection
//              wheel that opens at the hand and must stay put while the hand moves to pick an entry.
// The value is never saved, and it goes inactive when Lua stops updating it (script reset, error).
// Each rectangle must fit the ATLAS_WIDTH x ATLAS_HEIGHT atlas in UI pixels (2048 x 1024); a bigger one is skipped.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "Borderlands4ReticleLayer.hpp"

namespace vrmod::bl4_hud_panels {
constexpr uint32_t ATLAS_WIDTH = 2048;
constexpr uint32_t ATLAS_HEIGHT = 1024;
constexpr uint32_t ATLAS_GUTTER = 2;
constexpr uint32_t MAX_PANELS = 6;
constexpr float REFERENCE_WIDTH = 2560.0f;
constexpr float REFERENCE_HEIGHT = 1600.0f;
constexpr auto STALE_AFTER = std::chrono::milliseconds{500};
constexpr uint32_t EDGE_WIDTH = 2;    // pixels of each rectangle side tested for other HUD content
constexpr float EDGE_ALPHA = 0.05f;   // UI alpha above this counts as content (empty UI pixels are about 0.01)

enum Anchor : int { ANCHOR_LEFT = 0, ANCHOR_CENTER = 1, ANCHOR_RIGHT = 2, ANCHOR_FRACTION = 3 };
enum Attach : int { ATTACH_LEFT_CONTROLLER = 0, ATTACH_RIGHT_CONTROLLER = 1, ATTACH_HEAD = 2 };

struct Panel {
    float x{0.0f};
    float y{0.0f};
    float w{0.0f};
    float h{0.0f};
    int anchor{ANCHOR_LEFT};
    int attach{ATTACH_LEFT_CONTROLLER};
    glm::vec3 location_cm{0.0f};
    glm::vec3 rotation_deg{0.0f}; // pitch, yaw, roll
    float width_cm{10.0f};
    bool face_head{true};
    uint32_t latch{0}; // > 0 = attach pose taken once per value (see the header comment)
};

struct State {
    bool active{false};
    uint32_t count{0};
    std::array<Panel, MAX_PANELS> panels{};
};

// one panel's rectangle in the UI texture and its place in the atlas
struct Region {
    uint32_t panel{0};
    uint32_t src_x{0};
    uint32_t src_y{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t atlas_x{0};
    uint32_t atlas_y{0};
};

// what the last UI copy put into the atlas and cleared from the UI (AFR copies the UI on right-eye frames only)
struct Frame {
    bool valid{false};
    State state{};
    uint32_t count{0};
    std::array<Region, MAX_PANELS> regions{};
};

// true when both frames put the same rectangles in the same atlas places
inline bool same_layout(const Frame& a, const Frame& b) {
    if (a.count != b.count) {
        return false;
    }

    for (uint32_t i = 0; i < a.count; ++i) {
        const auto& x = a.regions[i];
        const auto& y = b.regions[i];
        if (x.panel != y.panel || x.src_x != y.src_x || x.src_y != y.src_y || x.width != y.width ||
            x.height != y.height || x.atlas_x != y.atlas_x || x.atlas_y != y.atlas_y)
        {
            return false;
        }
    }

    return true;
}

// Places the panels selected by shown_mask (bit = panel index). A panel that does not fit stays on the normal HUD.
inline Frame build_frame(const State& state, uint32_t ui_width, uint32_t ui_height, uint32_t shown_mask) {
    Frame frame{};
    frame.state = state;

    if (!state.active || ui_width == 0 || ui_height == 0) {
        return frame;
    }

    const auto ui_w = (float)ui_width;
    const auto ui_h = (float)ui_height;
    const auto scale = ui_h / REFERENCE_HEIGHT;
    uint32_t cursor_x = 0;
    uint32_t row_y = 0;
    uint32_t row_height = 0;

    for (uint32_t i = 0; i < state.count && i < MAX_PANELS; ++i) {
        if ((shown_mask & (1u << i)) == 0) {
            continue;
        }

        const auto& panel = state.panels[i];
        auto left = panel.x * scale;
        auto top = ui_h - (REFERENCE_HEIGHT - panel.y) * scale;
        auto right = left + panel.w * scale;
        auto bottom = top + panel.h * scale;

        if (panel.anchor == ANCHOR_FRACTION) {
            left = panel.x * ui_w;
            top = panel.y * ui_h;
            right = (panel.x + panel.w) * ui_w;
            bottom = (panel.y + panel.h) * ui_h;
        } else if (panel.anchor == ANCHOR_CENTER) {
            left = ui_w * 0.5f + (panel.x - REFERENCE_WIDTH * 0.5f) * scale;
            right = left + panel.w * scale;
        } else if (panel.anchor == ANCHOR_RIGHT) {
            left = ui_w - (REFERENCE_WIDTH - panel.x) * scale;
            right = left + panel.w * scale;
        }

        const auto x0 = (uint32_t)std::clamp(std::floor(left), 0.0f, ui_w);
        const auto y0 = (uint32_t)std::clamp(std::floor(top), 0.0f, ui_h);
        const auto x1 = (uint32_t)std::clamp(std::ceil(right), 0.0f, ui_w);
        const auto y1 = (uint32_t)std::clamp(std::ceil(bottom), 0.0f, ui_h);

        if (x1 <= x0 + 8 || y1 <= y0 + 8) {
            continue;
        }

        const auto width = x1 - x0;
        const auto height = y1 - y0;

        if (cursor_x + width > ATLAS_WIDTH) {
            cursor_x = 0;
            row_y += row_height + ATLAS_GUTTER;
            row_height = 0;
        }

        if (width > ATLAS_WIDTH || row_y + height > ATLAS_HEIGHT) {
            continue;
        }

        frame.regions[frame.count++] = Region{i, x0, y0, width, height, cursor_x, row_y};
        cursor_x += width + ATLAS_GUTTER;
        row_height = (std::max)(row_height, height);
    }

    frame.valid = frame.count > 0;
    return frame;
}

class StateValue : public IModValue {
public:
    // bl4_only: inactive outside Borderlands 4 (BL4_HudPanels); false for the generic UI_Panels value
    StateValue(std::string_view config_name, bool bl4_only)
        : m_config_name{config_name}, m_bl4_only{bl4_only}
    {
    }

    bool draw(std::string_view) override { return false; }
    void draw_value(std::string_view) override {}
    void config_load(const utility::Config&, bool) override {}
    void config_save(utility::Config&) override {}

    void set(const std::string& value) override {
        State parsed{};
        size_t position = value.find(';');

        if (!value.empty() && value[0] == '1') {
            while (position != std::string::npos && parsed.count < MAX_PANELS) {
                const auto start = position + 1;
                position = value.find(';', start);
                const auto item = value.substr(start, position == std::string::npos ? std::string::npos : position - start);

                float v[15]{};
                const auto count = std::sscanf(item.c_str(), "%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f",
                    &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12], &v[13],
                    &v[14]);

                // 14 fields, or 15 with the optional latch
                if ((count != 14 && count != 15) || !std::all_of(std::begin(v), std::end(v), [](float f) { return std::isfinite(f); }) ||
                    v[2] <= 0.0f || v[3] <= 0.0f || v[12] <= 0.0f)
                {
                    continue;
                }

                auto& panel = parsed.panels[parsed.count++];
                panel.x = v[0];
                panel.y = v[1];
                panel.w = v[2];
                panel.h = v[3];
                panel.anchor = std::clamp((int)v[4], (int)ANCHOR_LEFT, (int)ANCHOR_FRACTION);
                panel.attach = std::clamp((int)v[5], (int)ATTACH_LEFT_CONTROLLER, (int)ATTACH_HEAD);
                panel.location_cm = {v[6], v[7], v[8]};
                panel.rotation_deg = {v[9], v[10], v[11]};
                panel.width_cm = std::clamp(v[12], 1.0f, 100.0f);
                panel.face_head = v[13] != 0.0f;
                panel.latch = count == 15 && v[14] >= 1.0f ? (uint32_t)(std::min)(v[14], 4.0e9f) : 0u;
            }

            parsed.active = parsed.count > 0;
        }

        std::scoped_lock _{m_mtx};
        m_state = parsed;
        m_raw = value;
        m_updated = std::chrono::steady_clock::now();
    }

    std::string get() const override {
        std::scoped_lock _{m_mtx};
        return m_raw;
    }

    std::string get_config_name() const override { return m_config_name; }
    std::string_view get_config_name_view() const override { return m_config_name; }

    // the state to use this frame: inactive when Lua has stopped updating it (and outside Borderlands 4 for BL4_HudPanels)
    State snapshot() const {
        if (m_bl4_only && !bl4_reticle::is_current_game()) {
            return State{};
        }

        std::scoped_lock _{m_mtx};
        if (!m_state.active || std::chrono::steady_clock::now() - m_updated > STALE_AFTER) {
            return State{};
        }

        return m_state;
    }

private:
    const std::string m_config_name;
    const bool m_bl4_only;
    mutable std::mutex m_mtx{};
    State m_state{};
    std::string m_raw{};
    std::chrono::steady_clock::time_point m_updated{};
};
}
