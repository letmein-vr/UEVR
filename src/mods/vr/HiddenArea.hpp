#pragma once
// The part of an eye's picture that the headset's lens never shows, as rectangles to fill in the depth buffer before
// anything is drawn: what lies there is then rejected and never shaded. The shape is the headset's own mesh
// (XR_KHR_visibility_mask) or, as SteamVR gives some headsets an empty one, everything outside a circle around the lens axis
// that reaches the picture's farthest side. Both follow the eye's own angles, so an off-centre or canted lens is right by itself.
// Pure arithmetic, tested on its own (tests/QuadViewsTests.cpp).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "QuadViews.hpp"

namespace uevr::quad_views {
struct Lens { // Tangents. Up is positive, left and down negative.
    float left{}, right{}, up{}, down{};
    bool usable() const { return std::isfinite(left) && std::isfinite(right) && std::isfinite(up) && std::isfinite(down) && left < right && down < up; }
};
struct HiddenArea {
    std::vector<Rect> rects{}; // Pixels of the view, from its top left corner.
    float share{};
    enum Shape { NOTHING, MESH, CIRCLE, TOO_LARGE } shape{};
};
struct EyeLens { Lens lens{}; std::vector<float> mesh{}; }; // mesh: hidden triangles, x and y of each corner as tangents.

// projection: what the view is drawn with. circle_percent: the circle's radius against the farthest side. mesh_margin: pixels
// left drawn around the headset's own shape. Both keep a rim: the game brightens what lies next to black.
inline HiddenArea hidden_area(const EyeLens& eye, const Matrix& projection, uint32_t w, uint32_t h, float circle_percent, int mesh_margin = 2) {
    constexpr int BAND = 8, LEAST = 8; // Rows per rectangle; narrowest rectangle.
    constexpr float MOST = 0.5f;                   // More than this is a mistake, not a lens.
    const auto& lens = eye.lens;
    HiddenArea out{};
    if (!lens.usable() || !usable(projection) || w < 64 || h < 64 || w > 8192 || h > 8192) { return out; }
    const int width = int(w), height = int(h);
    std::vector<uint8_t> hidden(size_t(w) * h);

    // A mesh in other units would black out the view, so all of it must lie within the eye's angles.
    const float slack_x = 0.05f * (lens.right - lens.left), slack_y = 0.05f * (lens.up - lens.down);
    bool mesh = !eye.mesh.empty() && eye.mesh.size() % 6 == 0;
    for (size_t i = 0; mesh && i < eye.mesh.size(); i += 2) {
        const float x = eye.mesh[i], y = eye.mesh[i + 1];
        mesh = x >= lens.left - slack_x && x <= lens.right + slack_x && y >= lens.down - slack_y && y <= lens.up + slack_y;
    }
    out.shape = mesh ? HiddenArea::MESH : HiddenArea::CIRCLE;
    const int margin = mesh ? std::clamp(mesh_margin, 2, 128) : 2; // At least two pixels, for filters.
    for (size_t t = 0; mesh && t < eye.mesh.size(); t += 6) {
        std::array<Point, 3> p{};
        for (size_t i = 0; i < 3; ++i) { p[i] = tangents_to_pixel({eye.mesh[t + i * 2], eye.mesh[t + i * 2 + 1]}, projection, w, h); }
        const auto range = [](float a, float b, float c, int size) {
            return std::array{std::clamp(int(std::floor((std::min)({a, b, c}))), 0, size), std::clamp(int(std::ceil((std::max)({a, b, c}))), 0, size)};
        };
        const auto xs = range(p[0].x, p[1].x, p[2].x, width), ys = range(p[0].y, p[1].y, p[2].y, height);
        const auto side = [](const Point& a, const Point& b, float x, float y) { return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x); };
        for (int y = ys[0]; y < ys[1]; ++y) for (int x = xs[0]; x < xs[1]; ++x) {
            const float a = side(p[0], p[1], x + 0.5f, y + 0.5f), b = side(p[1], p[2], x + 0.5f, y + 0.5f), c = side(p[2], p[0], x + 0.5f, y + 0.5f);
            if ((a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0)) { hidden[size_t(y) * w + x] = 1; }
        }
    }
    const float radius = circle_percent / 100 * (std::max)({-lens.left, lens.right, lens.up, -lens.down});
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        const auto at = pixel_to_tangents({x + 0.5f, y + 0.5f}, projection, w, h);
        const bool outside = at.x < lens.left || at.x > lens.right || at.y > lens.up || at.y < lens.down; // Drawn, but not sent to the headset.
        if (outside || (!mesh && radius > 0 && at.x * at.x + at.y * at.y > radius * radius)) { hidden[size_t(y) * w + x] = 1; }
    }

    // A rectangle may only hold pixels that are farther than the margin from everything shown.
    std::vector<uint8_t> row(w), open(w);
    std::vector<Rect> last{};
    uint64_t area{};
    for (int top = 0; top < height; top += BAND) {
        const int bottom = (std::min)(top + BAND, height);
        std::fill(open.begin(), open.end(), uint8_t{1});
        for (int y = (std::max)(top - margin, 0); y < (std::min)(bottom + margin, height); ++y) {
            for (int x = 0; x < width; ++x) { open[x] &= hidden[size_t(y) * w + x]; }
        }
        std::fill(row.begin(), row.end(), uint8_t{1});
        for (int x = 0; x < width; ++x) {
            if (!open[x]) { std::fill(row.begin() + (std::max)(x - margin, 0), row.begin() + (std::min)(x + margin + 1, width), uint8_t{0}); }
        }
        std::vector<Rect> runs{};
        for (int x = 0; x < width;) {
            if (!row[x]) { ++x; continue; }
            const int from = x;
            while (x < width && row[x]) { ++x; }
            if (x - from >= LEAST) { runs.push_back({from, top, uint32_t(x - from), uint32_t(bottom - top)}); area += uint64_t(x - from) * (bottom - top); }
        }
        const bool same = !runs.empty() && std::equal(runs.begin(), runs.end(), last.begin(), last.end(), [](const Rect& a, const Rect& b) { return a.x == b.x && a.w == b.w; });
        if (same) { for (size_t i = 0; i < runs.size(); ++i) { out.rects[out.rects.size() - runs.size() + i].h += runs[i].h; } }
        else { out.rects.insert(out.rects.end(), runs.begin(), runs.end()); }
        last = std::move(runs);
    }
    out.share = float(area) / (float(w) * h);
    if (out.share > MOST) { out.rects.clear(); out.shape = HiddenArea::TOO_LARGE; }
    else if (out.rects.empty()) { out.shape = HiddenArea::NOTHING; }
    return out;
}
} // namespace uevr::quad_views
