#pragma once
// Eye-tracked quad views: where the four views go, and what each one sees.
// Pure arithmetic. No Direct3D, OpenXR or engine types, so it is tested on its own
// (tests/QuadViewsTests.cpp).
//
// View order everywhere: 0 outer left, 1 inner left, 2 outer right, 3 inner right.
// The engine ties a SECONDARY view to the nearest PRIMARY view before it. In this order (outer PRIMARY,
// inner SECONDARY) an inner view shares only with the outer view of its own eye, which has the same origin.
// An outer view shows the whole eye at low density. An inner view shows a window around
// the gaze at full density, from the same eye position: only its projection differs.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
// (std::min) and (std::max) below: brackets keep the Windows.h min and max macros out.

namespace uevr::quad_views {
inline constexpr uint32_t VIEW_COUNT = 4;
constexpr uint32_t eye_of(uint32_t view) { return view >> 1; }
constexpr bool is_inner(uint32_t view) { return (view & 1) != 0; }
constexpr uint32_t view_of(uint32_t eye, bool inner) { return eye * 2 + (inner ? 1 : 0); }

struct Rect { int32_t x{}, y{}; uint32_t w{}, h{}; };
struct Point { float x{}, y{}; };

// ---- Layout: a 2x2 grid, a column per eye, outer views above inner ones ----
struct Layout {
    uint32_t eye_w{}, eye_h{};     // One whole eye, as submitted to the headset.
    uint32_t view_w{}, view_h{};   // An inner view: its pixels are those of the whole eye.
    uint32_t outer_w{}, outer_h{}; // An outer view: the whole eye, smaller.
    constexpr uint32_t column() const { return (std::max)(view_w, outer_w); }
    constexpr uint32_t target_w() const { return column() * 2; }
    constexpr uint32_t target_h() const { return outer_h + view_h; }
    constexpr Rect rect(uint32_t view) const {
        const auto x = int32_t(eye_of(view) * column());
        return is_inner(view) ? Rect{x, int32_t(outer_h), view_w, view_h} : Rect{x, 0, outer_w, outer_h};
    }
    // Pixels drawn against two whole eyes.
    constexpr float pixel_share() const { return eye_w && eye_h ? (float(view_w) * view_h + float(outer_w) * outer_h) / (float(eye_w) * eye_h) : 1.0f; }
    // UEVR's plain stereo target is two eyes side by side. Up to 50% the four views fit in it as it is.
    constexpr bool fits_stereo_target() const { return target_w() <= eye_w * 2 && target_h() <= eye_h; }
};
inline constexpr uint32_t GRID = 16;
constexpr uint32_t scaled_size(uint32_t axis, uint32_t percent) {
    // Down, never up, to the grid: rounding up at 50% would overflow the stereo target.
    const uint32_t size = uint32_t(uint64_t(axis) * std::clamp(percent, 25u, 70u) / 100) / GRID * GRID;
    return (std::min)((std::max)(size, GRID * 2), axis);
}
// The sharp area's size as it can be drawn. An outer and an inner view lie one above the other in a picture as high as one eye, so
// their two percentages may be 100 together: 65 beside 35, and 50 beside 50. More would switch the quad views off.
inline constexpr uint32_t SHARP_LEAST = 35, SHARP_MOST = 65;
constexpr uint32_t sharp_percent(long wanted, uint32_t outer_percent) {
    const long room = 100 - long((std::min)(outer_percent, 65u));
    return uint32_t(std::clamp(wanted, long(SHARP_LEAST), (std::min)(long(SHARP_MOST), room)));
}
constexpr Layout make_layout(uint32_t eye_w, uint32_t eye_h, uint32_t inner_percent, uint32_t outer_percent) {
    return {eye_w, eye_h, scaled_size(eye_w, inner_percent), scaled_size(eye_h, inner_percent), scaled_size(eye_w, outer_percent), scaled_size(eye_h, outer_percent)};
}
constexpr Layout make_layout(uint32_t eye_w, uint32_t eye_h, uint32_t percent) { return make_layout(eye_w, eye_h, percent, percent); }

// ---- Projections, in Unreal's convention: row vectors, +Z forward, w = z ----
using Matrix = std::array<std::array<double, 4>, 4>; // [row][column]

inline bool usable(const Matrix& m) {
    for (const auto& row : m) for (const double v : row) if (!std::isfinite(v)) { return false; }
    return m[0][0] > 0 && m[1][1] > 0 && m[2][3] == 1 && m[3][3] == 0;
}
// A gaze as tangents (x right, y up, 0,0 straight ahead) to a pixel of the whole eye, y down, and back.
inline Point tangents_to_pixel(Point t, const Matrix& m, uint32_t w, uint32_t h) {
    return {float((t.x * m[0][0] + m[2][0] + 1) * 0.5 * w), float((1 - (t.y * m[1][1] + m[2][1])) * 0.5 * h)};
}
inline Point pixel_to_tangents(Point p, const Matrix& m, uint32_t w, uint32_t h) {
    return {float((p.x / w * 2.0 - 1 - m[2][0]) / m[0][0]), float((1 - p.y / h * 2.0 - m[2][1]) / m[1][1])};
}
// The projection whose picture is exactly `window` (pixels of the whole eye) of the picture `m` draws.
// Depth is left alone, so a point has the same depth in the inner and the outer view.
inline Matrix window_projection(const Matrix& m, const Rect& window, uint32_t w, uint32_t h) {
    const double sx = double(window.w) / w, sy = double(window.h) / h;
    const double cx = (2.0 * window.x + window.w) / w - 1, cy = 1 - (2.0 * window.y + window.h) / h;
    Matrix out = m;
    for (int row = 0; row < 4; ++row) {
        out[row][0] = (m[row][0] - cx * m[row][3]) / sx;
        out[row][1] = (m[row][1] - cy * m[row][3]) / sy;
    }
    return out;
}

// ---- The window around the gaze ----
class WindowPlacer {
public:
    // Snapped to the grid, with one step of dead zone so tracker noise does not move it, and kept inside the picture.
    Rect place(const Layout& layout, Point gaze_pixel) {
        if (!std::isfinite(gaze_pixel.x) || !std::isfinite(gaze_pixel.y)) { gaze_pixel = {layout.eye_w * 0.5f, layout.eye_h * 0.5f}; }
        m_x = axis(gaze_pixel.x, layout.eye_w, layout.view_w, m_x);
        m_y = axis(gaze_pixel.y, layout.eye_h, layout.view_h, m_y);
        m_has = true;
        return {m_x, m_y, layout.view_w, layout.view_h};
    }
    void reset() { *this = {}; }
private:
    int32_t axis(float centre, uint32_t whole, uint32_t size, int32_t last) const {
        const int32_t room = int32_t(whole) - int32_t(size);
        if (room <= 0) { return 0; }
        const float wanted = std::clamp(centre - size * 0.5f, 0.0f, float(room));
        const bool keep = m_has && std::fabs(wanted - float(last)) < float(GRID);
        return std::clamp(keep ? last : int32_t(std::lround(wanted / GRID)) * int32_t(GRID), 0, room);
    }
    bool m_has{};
    int32_t m_x{}, m_y{};
};

// ---- Gaze smoothing, in tangents: 50 ms to follow, hold a blink 180 ms, then glide ahead over 250 ms ----
class GazeFilter {
public:
    static constexpr double SMOOTH_MS = 50, HOLD_MS = 180, RETURN_MS = 250;
    Point update(bool valid, Point sample, double now_ms) {
        if (valid && std::isfinite(sample.x) && std::isfinite(sample.y)) {
            const double k = m_has ? 1 - std::exp(-(std::max)(now_ms - m_last_ms, 0.0) / SMOOTH_MS) : 1;
            // Carry on from wherever the glide had reached, so the end of a blink is not a jump.
            const Point from = m_has ? m_shown : sample;
            m_held = m_shown = {float(from.x + k * (sample.x - from.x)), float(from.y + k * (sample.y - from.y))};
            m_has = true;
            m_valid_ms = m_last_ms = now_ms;
            return m_shown;
        }
        if (!m_has) { return {}; }
        m_last_ms = now_ms;
        const float left = float(1 - std::clamp((now_ms - m_valid_ms - HOLD_MS) / RETURN_MS, 0.0, 1.0));
        m_shown = {m_held.x * left, m_held.y * left};
        if (left <= 0) { m_has = false; }
        return m_shown;
    }
private:
    bool m_has{};
    double m_last_ms{}, m_valid_ms{};
    Point m_held{}, m_shown{};
};

// ---- Compositing: how much of the inner view a pixel centre of the whole eye takes ----
// 1 inside, 0 outside, a soft band of 20% of half the window just inside its edge. No band where the window
// meets the edge of the picture. The compositor's shader must do the same.
inline float inner_weight(Point p, const Rect& window, uint32_t eye_w, uint32_t eye_h) {
    const float l = p.x - window.x, t = p.y - window.y, r = window.w - l, b = window.h - t;
    if (l < 0 || t < 0 || r <= 0 || b <= 0) { return 0; }
    const float band_x = window.w * 0.1f, band_y = window.h * 0.1f;
    float weight = 1;
    if (window.x > 0) { weight = (std::min)(weight, l / band_x); }
    if (window.y > 0) { weight = (std::min)(weight, t / band_y); }
    if (window.x + int64_t(window.w) < eye_w) { weight = (std::min)(weight, r / band_x); }
    if (window.y + int64_t(window.h) < eye_h) { weight = (std::min)(weight, b / band_y); }
    return weight;
}

// ---- A part of the eye as a picture of its own ----
// whole: left, right, up, down as tangents, of the part of the picture within `bounds` (left, right, top, bottom, 0..1).
// Returns the same four of `part`, in pixels of the whole eye.
inline std::array<double, 4> part_tangents(const std::array<double, 4>& whole, const std::array<double, 4>& bounds, const Rect& part, uint32_t eye_w, uint32_t eye_h) {
    const auto at = [](double from, double to, double low, double high, double p) { return from + (to - from) * (p - low) / (high - low); };
    const double x0 = double(part.x) / eye_w, x1 = double(part.x + int64_t(part.w)) / eye_w, y0 = double(part.y) / eye_h, y1 = double(part.y + int64_t(part.h)) / eye_h;
    return {at(whole[0], whole[1], bounds[0], bounds[1], x0), at(whole[0], whole[1], bounds[0], bounds[1], x1),
        at(whole[2], whole[3], bounds[2], bounds[3], y0), at(whole[2], whole[3], bounds[2], bounds[3], y1)};
}
// Outer views and inner views handed to the headset as two pictures, for OFXR-Bridge: it makes frames of what was drawn, not of the enlarged whole.
struct Split { bool active{}; Layout layout{}; std::array<Rect, 2> windows{}; };
// It finds the movement belonging to a picture by its size alone, so the two must differ.
constexpr bool can_split(const Layout& l) { return l.eye_w > 0 && l.eye_h > 0 && l.outer_w > 0 && l.view_w > 0 && (l.outer_w != l.view_w || l.outer_h != l.view_h); }

// ---- What must be in place before four views may be drawn ----
// Off unless every one is ready: without single pass the extra views cost more CPU than they save, and the
// engine turns Lumen off above two views and gives later pairs the first pair's sun shadows and no hair.
struct Requirements {
    bool supported_game{}, native_stereo{}, headset{}, view_states{}; // The way UEVR is running.
    bool single_pass{}, lumen{}, sun_shadows{}, hair{}, compositor{}; // Pieces this feature installs.
    constexpr const char* missing() const {
        return !supported_game ? "this game or renderer is not supported"
            : !native_stereo ? "needs Native Stereo with Native Stereo Fix off"
            : !headset ? "waits for the headset"
            : !view_states ? "the per-view history is not set up yet"
            : !single_pass ? "single-pass drawing is not available"
            : !lumen ? "the Lumen view limit is not patched"
            : !sun_shadows ? "the sun shadow lookup is not patched"
            : !hair ? "the hair pass is not patched"
            : !compositor ? "the compositor is not ready" : nullptr;
    }
};

struct Pose { std::array<double, 3> location{}, rotation{}; }; // Unreal's: centimetres; pitch, yaw, roll in degrees.
// Forward, right and up of a camera, as FRotationMatrix has them.
inline std::array<std::array<double, 3>, 3> axes_of(const std::array<double, 3>& rotation) {
    constexpr double RADIANS = 3.14159265358979323846 / 180;
    const double sp = std::sin(rotation[0] * RADIANS), cp = std::cos(rotation[0] * RADIANS), sy = std::sin(rotation[1] * RADIANS), cy = std::cos(rotation[1] * RADIANS);
    const double sr = std::sin(rotation[2] * RADIANS), cr = std::cos(rotation[2] * RADIANS);
    return {{{cp * cy, cp * sy, sp}, {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp}, {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp}}};
}
// What one of the four views sees, for the frame warp.
struct WarpView { Pose pose{}; Matrix lens{}; std::array<double, 3> body{}; }; // body: where the game had the camera, before the head was added.

// What the compositor needs to know about a frame.
// `eye`: with the frame warp only this eye was drawn, in the left column whichever it is.
struct DrawnFrame { uint32_t frame{}; Layout layout{}; std::array<Rect, 2> windows{}; std::optional<uint32_t> eye{}; std::array<WarpView, VIEW_COUNT> views{}; bool both_centres{};
    // The same four views when each was last drawn, and in which frame: what the engine compares this frame with.
    std::array<WarpView, VIEW_COUNT> before{}; std::array<std::optional<uint32_t>, VIEW_COUNT> drawn_before{};
    std::array<double, 3> last_body{}; // In the frame before this one, whichever eye that drew.
    std::array<double, 10> glass{}; }; // A picture shown on a scope's lens: its middle, how wide it is, where it points, and the way to a second lens. Nought: none.

// "x y z reach" of a scope's lens in the world, from the scripts, on the game's thread.
void set_glass(const char* text);

// ---- Which frame is being presented ----
// UEVR's own count is read while the next frame is already starting, and now and then it is read just before that:
// 12, 12, 14 for the frames 12, 13, 14. Taking the second 12 for the same picture again would show four raw views.
class PresentOrder {
public:
    // shown: UEVR's number of the frame presented. started: the last frame begun, normally one more.
    // Nothing when the picture was presented before.
    std::optional<uint32_t> next(uint32_t shown, uint32_t started) {
        if (m_last) {
            const uint32_t following = *m_last + 1;
            if (started == *m_last || (shown == *m_last && started == following && m_late)) { return std::nullopt; }
            // Once late is a late count. Twice running means we are the ones ahead.
            const bool late = started == following;
            if (started == following + 1 || (late && !m_late)) {
                m_late = late;
                return m_last = following;
            }
        }
        m_late = false;
        if (m_last == shown) { return std::nullopt; }
        return m_last = shown;
    }
    // The frame it must be if it was new after all.
    std::optional<uint32_t> following() const { return m_last ? std::optional{*m_last + 1} : std::nullopt; }
private:
    std::optional<uint32_t> m_last{};
    bool m_late{};
};

// ---- One frame of four views, on the game thread ----
class Frame {
public:
    // Decided once per frame, so a setting changed halfway cannot mix two and four views.
    // one_eye: only one eye's two views, the other eye's in the next frame. both_centres: and the other eye's inner view too.
    bool begin(uint32_t frame, bool wanted, uint32_t eye_w, uint32_t eye_h, uint32_t inner_percent, uint32_t outer_percent, bool one_eye = false, bool both_centres = false) {
        if (m_begun && m_frame == frame) { return m_active; }
        if (m_active) { for (uint32_t i = 0; i < view_count(); ++i) { m_before[view(i)] = m_views[view(i)]; m_drawn_before[view(i)] = m_frame; } }
        m_last_body = m_begun && m_frame + 1 == frame && m_has_body ? std::optional{m_body} : std::nullopt;
        m_has_body = false;
        m_glass = {};
        m_begun = true;
        m_frame = frame;
        m_has_pose = {};
        m_layout = make_layout(eye_w, eye_h, inner_percent, outer_percent);
        m_active = wanted && m_layout.fits_stereo_target();
        m_one_eye = m_active && one_eye;
        m_both_centres = m_one_eye && both_centres;
        if (m_one_eye) { m_eye ^= 1; }
        return m_active;
    }
    bool active(uint32_t frame) const { return m_active && m_frame == frame; }
    const Layout& layout() const { return m_layout; }
    bool one_eye() const { return m_one_eye; }
    bool both_centres() const { return m_both_centres; }
    uint32_t view_count() const { return m_both_centres ? 3 : m_one_eye ? 2 : VIEW_COUNT; }
    // The engine numbers the views it draws from nought; which of the four that one is, and where it is drawn.
    uint32_t view(uint32_t index) const { return !m_one_eye ? index : index == 2 ? view_of(m_eye ^ 1, true) : view_of(m_eye, is_inner(index)); }
    // Whatever is alone goes to the left column.
    Rect rect(uint32_t view) const { return m_layout.rect(m_one_eye && !(m_both_centres && is_inner(view)) ? view_of(0, is_inner(view)) : view); }
    // The camera of an eye is worked out once, for its outer view: working it out also moves the player.
    void set_pose(uint32_t view, const Pose& pose) { m_pose[eye_of(view)] = pose; m_has_pose[eye_of(view)] = true; }
    void set_body(const std::array<double, 3>& place) { m_body = place; m_has_body = true; }
    // The scripts say where, each frame that a scope shows its picture, once the gun is placed.
    void set_glass(const std::array<double, 10>& glass) { m_glass = glass; }
    const Pose* pose(uint32_t view) const { return m_has_pose[eye_of(view)] ? &m_pose[eye_of(view)] : nullptr; }
    // The window is placed with the eye's whole projection, and both of its views use the same one.
    Matrix projection(uint32_t view, const Matrix& whole, Point gaze_tangents) {
        const auto eye = eye_of(view);
        m_views[view] = {m_pose[eye], whole, m_body};
        if (!is_inner(view) || !usable(whole)) { return whole; }
        if (!m_one_eye) { m_views[view_of(eye, false)] = m_views[view]; } // With both eyes drawn nobody asks for the outer view's, which is the whole one.
        m_window[eye] = m_placer[eye].place(m_layout, tangents_to_pixel(gaze_tangents, whole, m_layout.eye_w, m_layout.eye_h));
        return m_views[view].lens = window_projection(whole, m_window[eye], m_layout.eye_w, m_layout.eye_h);
    }
    const Rect& window(uint32_t eye) const { return m_window[eye & 1]; }
    DrawnFrame drawn() const { return {m_frame, m_layout, m_window, m_one_eye ? std::optional{m_eye} : std::nullopt, m_views, m_both_centres, m_before, m_drawn_before, m_last_body.value_or(m_body), m_glass}; }
private:
    bool m_begun{}, m_active{}, m_one_eye{}, m_both_centres{};
    uint32_t m_frame{}, m_eye{};
    Layout m_layout{};
    std::array<Pose, 2> m_pose{};
    std::array<double, 3> m_body{};
    std::optional<std::array<double, 3>> m_last_body{};
    bool m_has_body{};
    std::array<double, 10> m_glass{};
    std::array<WarpView, VIEW_COUNT> m_views{}, m_before{};
    std::array<std::optional<uint32_t>, VIEW_COUNT> m_drawn_before{};
    std::array<bool, 2> m_has_pose{};
    std::array<WindowPlacer, 2> m_placer{};
    std::array<Rect, 2> m_window{};
};
} // namespace uevr::quad_views
