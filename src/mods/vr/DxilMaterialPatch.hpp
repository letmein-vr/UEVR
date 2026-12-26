#pragma once
// Lets one run of a Nanite material's compute shader shade the pixels of every view.
//
// The engine sorts a picture's pixels by material and starts one job per material. Which pixel a thread shades it reads
// from that list; everything else about the view comes from the camera, a constant buffer. The views' cameras lie
// CAMERA_STRIDE bytes apart (PairedDraws.hpp), and each says which part of the picture is its own. So each thread looks up
// whose part its pixel lies in and reads that camera.
//
// Works on the text form of Shader Model 6.6 DXIL. The caller assembles, validates and signs the result; the validator
// also proves that the view is known wherever the camera is read. Anything not wholly understood is refused.
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "DxilCameraPatch.hpp"

namespace uevr::quad_views::dxil {
inline constexpr uint32_t CAMERA_VIEWS = 4;
inline constexpr uint32_t CAMERA_RECT_ROW = 153; // View.ViewRectMinAndSize: left, top, width, height as whole numbers.

inline CameraPatch patch_material_shader(std::string_view text) {
    const auto fail = [](const char* why) { return CameraPatch{{}, 0, why}; };
    std::vector<std::string> lines{};
    for (size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        auto line = text.substr(at, end == text.npos ? text.npos : end - at);
        if (!line.empty() && line.back() == '\r') { line.remove_suffix(1); }
        if (line.starts_with("  ")) { if (const auto comment = line.find("  ;"); comment != line.npos) { line = line.substr(0, comment); } }
        lines.emplace_back(line);
        at = end == text.npos ? text.size() : end + 1;
    }
    const auto name_at = [](const std::string& l, size_t at) { // "%12" at this place, or nothing.
        if (at >= l.size() || l[at] != '%') { return std::string{}; }
        auto end = at + 1;
        while (end < l.size() && isdigit(uint8_t(l[end]))) { ++end; }
        return end > at + 1 ? l.substr(at, end - at) : std::string{};
    };
    const auto defined = [&](const std::string& l) { return l.starts_with("  %") && l.find(" = ") != l.npos ? name_at(l, 2) : std::string{}; };
    const auto uses = [&](const std::string& l, const std::string& name) {
        for (size_t at = l.find('%'); at != l.npos; at = l.find('%', at + 1)) { if (name_at(l, at) == name) { return true; } }
        return false;
    };

    // The camera among the constant buffers, and the kind of shader.
    size_t functions{}, camera_line = lines.size(), body = lines.size();
    bool compute{};
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        if (l.starts_with("define ")) { ++functions; body = i; }
        else if (l.ends_with(" = !{!\"cs\", i32 6, i32 6}")) { compute = true; }
        else if (l.starts_with("!") && l.find(", %hostlayout.View* undef,") != l.npos) { if (camera_line != lines.size()) { return fail("two cameras"); } camera_line = i; }
    }
    if (!compute) { return fail("not a 6.6 compute shader"); }
    if (functions != 1) { return fail("not one function"); }
    if (camera_line == lines.size()) { return {std::string{text}, 0, nullptr}; }
    const auto open = lines[camera_line].find("!{");
    auto buffer = fields(std::string_view{lines[camera_line]}.substr(open + 2, lines[camera_line].rfind('}') - open - 2));
    if (buffer.size() != 8 || buffer[5] != "i32 1" || !buffer[6].starts_with("i32 ")) { return fail("unexpected camera buffer"); }
    const auto bytes = uint32_t(std::stoul(buffer[6].substr(4)));
    if (bytes < (CAMERA_RECT_ROW + 1) * 16 || bytes > CAMERA_STRIDE) { return fail("unexpected camera size"); }
    const auto all = CAMERA_STRIDE * (CAMERA_VIEWS - 1) + bytes;
    const auto binding = "%dx.types.ResBind { " + buffer[4] + ", " + buffer[4] + ", " + buffer[3] + ", i8 2 }";
    const auto properties = "%dx.types.ResourceProperties { i32 13, " + buffer[6] + " }";
    buffer[1] = "%qv.Cameras* undef";
    buffer[6] = "i32 " + std::to_string(all);
    auto& camera = lines[camera_line];
    camera.resize(open + 2);
    for (size_t i = 0; i < buffer.size(); ++i) { camera += (i ? ", " : "") + buffer[i]; }
    camera += "}";

    // Its handle, and where the thread's pixel comes from: the place of the first thing written to a picture.
    std::string raw{}, handle{}, x{}, y{};
    bool reads_whole_numbers{};
    for (size_t i = body + 1; i < lines.size() && lines[i] != "}"; ++i) {
        auto& l = lines[i];
        if (l.find("@dx.op.createHandleFromBinding(") != l.npos && l.find(binding) != l.npos) { if (!raw.empty()) { return fail("the camera is bound twice"); } raw = defined(l); continue; }
        if (!raw.empty() && uses(l, raw)) {
            const auto at = l.find(properties);
            if (!handle.empty() || at == l.npos || l.find("@dx.op.annotateHandle(i32 216,") == l.npos) { return fail("unexpected use of the camera"); }
            handle = defined(l);
            l.replace(at, properties.size(), "%dx.types.ResourceProperties { i32 13, i32 " + std::to_string(all) + " }");
        }
        reads_whole_numbers |= l.find("@dx.op.cbufferLoadLegacy.i32(") != l.npos;
        if (x.empty() && l.find("@dx.op.textureStore.f32(") != l.npos) {
            const auto after = l.find(", i32 ", l.find("%dx.types.Handle "));
            const auto next = after != l.npos ? l.find(", i32 ", after + 6) : l.npos;
            if (next == l.npos) { return fail("unexpected picture"); }
            x = name_at(l, after + 6); y = name_at(l, next + 6);
        }
    }
    if (handle.empty()) { return {std::string{text}, 0, nullptr}; }
    if (x.empty() || y.empty() || !reads_whole_numbers) { return fail("its pixel was not found"); }

    std::vector<std::string> out{};
    out.reserve(lines.size() + 128);
    uint32_t reads{};
    bool x_known{}, y_known{}, view_known{};
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        if (i > body && !view_known && x_known && y_known && l.find(" = phi ") == l.npos) {
            view_known = true;
            const auto put = [&](const std::string& s) { out.push_back("  " + s); };
            std::string base = "0";
            for (uint32_t v = 1; v < CAMERA_VIEWS; ++v) {
                const auto n = std::to_string(v);
                const auto p = "%qv." + n + ".";
                put(p + "rect = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle " + handle + ", i32 " + std::to_string(v * CAMERA_STRIDE / 16 + CAMERA_RECT_ROW) + ")");
                static constexpr const char* PART[]{"left", "top", "width", "height"};
                for (int k = 0; k < 4; ++k) { put(p + PART[k] + " = extractvalue %dx.types.CBufRet.i32 " + p + "rect, " + std::to_string(k)); }
                put(p + "x = sub i32 " + x + ", " + p + "left"); // Left of it wraps to a huge number.
                put(p + "y = sub i32 " + y + ", " + p + "top");
                put(p + "in_x = icmp ult i32 " + p + "x, " + p + "width");
                put(p + "in_y = icmp ult i32 " + p + "y, " + p + "height");
                put(p + "in = and i1 " + p + "in_x, " + p + "in_y");
                put(p + "base = select i1 " + p + "in, i32 " + std::to_string(v * CAMERA_STRIDE / 16) + ", i32 " + base);
                base = p + "base";
            }
        }
        if (i > body && !defined(l).empty()) { x_known |= defined(l) == x; y_known |= defined(l) == y; }
        const auto call = l.find("@dx.op.cbufferLoadLegacy.");
        if (i > body && call != l.npos && uses(l, handle)) {
            const auto index = l.rfind(", i32 "), close = l.rfind(')');
            if (!view_known) { return fail("the camera is read before the pixel is known"); }
            if (index == l.npos || close == l.npos || close < index) { return fail("unexpected read of the camera"); }
            const auto row = "%qv.row" + std::to_string(reads++);
            out.push_back("  " + row + " = add i32 " + l.substr(index + 6, close - index - 6) + ", %qv." + std::to_string(CAMERA_VIEWS - 1) + ".base");
            out.push_back(l.substr(0, index + 6) + row + l.substr(close));
            continue;
        }
        if (i > body && uses(l, handle) && defined(l) != handle) { return fail("unexpected use of the camera"); }
        out.push_back(l);
    }
    if (reads == 0) { return {std::string{text}, 0, nullptr}; }
    CameraPatch result{{}, reads, nullptr};
    result.text.reserve(text.size() + 8192);
    for (const auto& l : out) {
        result.text += l;
        result.text += '\n';
        if (l.starts_with("target triple")) { result.text += "%qv.Cameras = type { [" + std::to_string((all + 3) / 4) + " x float] }\n"; }
    }
    return result;
}
} // namespace uevr::quad_views::dxil
