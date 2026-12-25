#pragma once
// NVIDIA's multi-view rendering for a game whose shaders we do not have, the Direct3D 12 way: view instancing.
//
// One draw runs once per view with SV_ViewID telling the views apart. The game's shaders know one camera, a constant
// buffer. The two views' cameras are put CAMERA_STRIDE bytes apart, and each read of the camera is moved by the view
// number times that. The arithmetic stays the game's own, so each view gets the depth a draw of its own would give it.
//
// Works on the text form of Shader Model 6.6 DXIL. The caller assembles, validates and signs the result.
// Anything not wholly understood is refused.
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "DxilViewPatch.hpp" // fields()

namespace uevr::quad_views::dxil {
inline constexpr uint32_t CAMERA_STRIDE = 8192;
struct CameraPatch { std::string text{}; uint32_t reads{}; const char* error{}; };

// `type`: the camera buffer's type in the shader. reads == 0 without an error: the shader has no use for the camera and is right as it is.
inline CameraPatch patch_camera_reads(std::string_view text, std::string_view type = "%hostlayout.View") {
    const auto fail = [](const char* why) { return CameraPatch{{}, 0, why}; };
    std::vector<std::string> lines{};
    for (size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        auto line = text.substr(at, end == text.npos ? text.npos : end - at);
        if (!line.empty() && line.back() == '\r') { line.remove_suffix(1); }
        lines.emplace_back(line);
        at = end == text.npos ? text.size() : end + 1;
    }
    std::map<int, size_t> node_line{};
    std::map<std::string, size_t> named{};
    int last{-1};
    size_t entry_line{}, functions{};
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        if (l.starts_with("define ")) { entry_line = i; ++functions; }
        const auto equals = l.find(" = ");
        if (l.size() < 2 || l[0] != '!' || equals == l.npos) { continue; }
        if (l[1] >= '0' && l[1] <= '9') { const int id = std::stoi(l.substr(1)); node_line[id] = i; last = (std::max)(last, id); }
        else { named[l.substr(1, equals - 1)] = i; }
    }
    if (functions != 1 || lines[entry_line].back() != '{') { return fail("not one function"); }
    const auto body = [&](size_t line) {
        const auto open = lines[line].find("!{"), close = lines[line].rfind('}');
        return open == std::string::npos || close == std::string::npos ? std::vector<std::string>{} : fields(std::string_view{lines[line]}.substr(open + 2, close - open - 2));
    };
    const auto number = [](const std::string& ref) { return ref.size() > 1 && ref[0] == '!' && ref[1] >= '0' && ref[1] <= '9' ? std::stoi(ref.substr(1)) : -1; };
    const auto node = [&](const std::string& ref) { const auto found = node_line.find(number(ref)); return found != node_line.end() ? body(found->second) : std::vector<std::string>{}; };
    const auto write = [&](const std::string& ref, const std::vector<std::string>& values) {
        std::string s = ref + " = !{";
        for (size_t i = 0; i < values.size(); ++i) { s += (i ? ", " : "") + values[i]; }
        lines[node_line.at(number(ref))] = s + "}";
    };

    const auto model = named.find("dx.shaderModel"), entries = named.find("dx.entryPoints");
    if (model == named.end() || entries == named.end() || body(model->second).empty() || body(entries->second).empty()) { return fail("no DXIL metadata"); }
    const auto version = node(body(model->second)[0]);
    if (version.size() != 3 || (version[0] != "!\"vs\"" && version[0] != "!\"ps\"") || version[1] != "i32 6" || version[2] != "i32 6") { return fail("not a 6.6 vertex or pixel shader"); }
    const auto entry_ref = body(entries->second)[0];
    auto entry = node(entry_ref);
    if (entry.size() != 5) { return fail("unexpected entry point"); }
    if (entry[3] == "null") { return {std::string{text}, 0, nullptr}; }

    // The camera among the constant buffers.
    const auto resources = node(entry[3]);
    if (resources.size() != 4) { return fail("unexpected resources"); }
    std::string camera{};
    if (resources[2] != "null") {
        for (const auto& ref : node(resources[2])) {
            const auto b = node(ref);
            if (b.size() == 8 && b[1].starts_with(std::string{type} + "* ")) { if (!camera.empty()) { return fail("two cameras"); } camera = ref; }
        }
    }
    if (camera.empty()) { return {std::string{text}, 0, nullptr}; }
    auto buffer = node(camera);
    const auto space = buffer[3], slot = buffer[4], size = buffer[6];
    const auto bytes = uint32_t(std::stoul(size.substr(4)));
    if (buffer[5] != "i32 1" || bytes == 0 || bytes > CAMERA_STRIDE) { return fail("unexpected camera buffer"); }
    const auto both = std::to_string(CAMERA_STRIDE + bytes);
    buffer[1] = "%qv.Cameras* undef";
    buffer[6] = "i32 " + both;
    write(camera, buffer);

    // Follow its handles to the reads.
    uint32_t reads{};
    std::set<std::string> raw{}, handles{};
    const auto binding = "@dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { " + slot + ", " + slot + ", " + space + ", i8 2 },";
    const auto uses = [](const std::string& l, const std::set<std::string>& names) {
        for (size_t at = l.find('%'); at != l.npos; at = l.find('%', at + 1)) {
            auto end = at + 1;
            while (end < l.size() && (isalnum(uint8_t(l[end])) || l[end] == '.' || l[end] == '_')) { ++end; }
            if (names.contains(l.substr(at, end - at))) { return true; }
        }
        return false;
    };
    std::vector<std::string> out{};
    for (size_t i = 0; i < lines.size(); ++i) {
        auto l = lines[i];
        if (i <= entry_line || l.starts_with("!") || l.starts_with("declare ")) {
            out.push_back(l);
            if (i == entry_line) {
                out.push_back("  %qv.view = call i32 @dx.op.viewID.i32(i32 138)");
                out.push_back("  %qv.base = mul i32 %qv.view, " + std::to_string(CAMERA_STRIDE / 16));
            }
            continue;
        }
        if (l.find("@dx.op.viewID.") != l.npos) { return fail("already uses the view number"); }
        const auto comment = l.find("  ;");
        if (comment != l.npos) { l.resize(comment); }
        const auto equals = l.find(" = ");
        const auto name = equals != l.npos && l.starts_with("  %") ? l.substr(2, equals - 2) : std::string{};
        if (l.find(binding) != l.npos) { raw.insert(name); out.push_back(l); continue; }
        if (uses(l, raw)) {
            const auto properties = l.find("%dx.types.ResourceProperties { i32 13, " + size + " }");
            if (l.find("@dx.op.annotateHandle(i32 216,") == l.npos || properties == l.npos) { return fail("unexpected use of the camera"); }
            handles.insert(name);
            out.push_back(l.substr(0, properties) + "%dx.types.ResourceProperties { i32 13, i32 " + both + " })");
            continue;
        }
        if (uses(l, handles)) {
            const auto call = l.find("@dx.op.cbufferLoadLegacy."), index = l.rfind(", i32 "), close = l.rfind(')');
            if (call == l.npos || index == l.npos || close == l.npos || close < index) { return fail("unexpected read of the camera"); }
            const auto row = "%qv.row" + std::to_string(reads++);
            out.push_back("  " + row + " = add i32 " + l.substr(index + 6, close - index - 6) + ", %qv.base");
            out.push_back(l.substr(0, index + 6) + row + l.substr(close));
            continue;
        }
        out.push_back(l);
    }
    if (reads == 0) { return {std::string{text}, 0, nullptr}; }

    // Say that it reads the view number: bit 21 of the shader flags (property 0).
    constexpr uint64_t uses_view_id = 1ull << 21;
    auto properties = node(entry[4]);
    bool flagged{};
    for (size_t i = 0; i + 1 < properties.size(); i += 2) {
        if (properties[i] == "i32 0") { properties[i + 1] = "i64 " + std::to_string(std::stoull(properties[i + 1].substr(4)) | uses_view_id); flagged = true; }
    }
    if (!flagged) { properties.insert(properties.begin(), {"i32 0", "i64 " + std::to_string(uses_view_id)}); }
    std::string added{};
    if (entry[4] == "null") {
        entry[4] = "!" + std::to_string(++last);
        added = entry[4] + " = !{";
        for (size_t i = 0; i < properties.size(); ++i) { added += (i ? ", " : "") + properties[i]; }
        added += "}\n";
        write(entry_ref, entry);
    } else { write(entry[4], properties); }

    CameraPatch result{{}, reads, nullptr};
    result.text.reserve(text.size() + 4096);
    for (const auto& l : out) {
        if (l.starts_with("!dx.viewIdState")) { continue; } // Wrong now. The assembler makes a new one.
        const auto id = l.find(" = ") != l.npos ? number(l) : -1;
        result.text += id >= 0 ? lines[node_line.at(id)] : l;
        result.text += '\n';
        if (l.starts_with("target triple")) { result.text += "%qv.Cameras = type { [" + std::to_string((CAMERA_STRIDE + bytes + 3) / 4) + " x float] }\n"; }
    }
    return result.text += "declare i32 @dx.op.viewID.i32(i32) nounwind readnone\n" + added, result;
}
} // namespace uevr::quad_views::dxil
