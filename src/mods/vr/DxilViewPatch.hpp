#pragma once
// Lets one of the game's pixel shaders run for the inner view inside the outer view's draw.
//
// Both views see the same picture, the inner one magnified, and the engine's constants describe the outer one.
// So the shader only has to be told which outer pixel an inner pixel lies on: wherever it reads SV_Position.xy,
//     outer = view 0 ? position : position * scale + offset
// with scale and offset in one constant buffer, PATCH_SPACE b0. Works on the text form of Shader Model 6.6 DXIL;
// the caller assembles, validates and signs the result.
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uevr::quad_views::dxil {
inline constexpr uint32_t PATCH_SPACE = 77;
struct PatchResult { std::string text{}; uint32_t reads{}; const char* error{}; };

inline std::vector<std::string> fields(std::string_view node) { // "a, !{b, c}, d" at the top level.
    std::vector<std::string> out{};
    int depth{};
    size_t start{};
    bool quoted{};
    for (size_t i = 0; i <= node.size(); ++i) {
        if (i == node.size() || (node[i] == ',' && depth == 0 && !quoted)) {
            auto part = node.substr(start, i - start);
            while (!part.empty() && part.front() == ' ') { part.remove_prefix(1); }
            out.emplace_back(part);
            start = i + 1;
        } else if (node[i] == '"') { quoted = !quoted; }
        else if (!quoted && (node[i] == '{' || node[i] == '[' || node[i] == '(')) { ++depth; }
        else if (!quoted && (node[i] == '}' || node[i] == ']' || node[i] == ')')) { --depth; }
    }
    return out;
}

// reads == 0 without an error: the shader does not look at its position and is fine as it is.
inline PatchResult patch_pixel_shader(std::string_view text) {
    const auto fail = [](const char* why) { return PatchResult{{}, 0, why}; };
    std::vector<std::string> lines{};
    for (size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        auto line = text.substr(at, end == text.npos ? text.npos : end - at);
        if (!line.empty() && line.back() == '\r') { line.remove_suffix(1); }
        lines.emplace_back(line);
        at = end == text.npos ? text.size() : end + 1;
    }

    // The metadata: !12 = !{...}
    std::map<int, size_t> node_line{};
    std::map<std::string, size_t> named{};
    int last{-1};
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        const auto equals = l.find(" = ");
        if (l.empty() || l[0] != '!' || equals == l.npos) { continue; }
        if (l[1] >= '0' && l[1] <= '9') { const int id = std::stoi(l.substr(1)); node_line[id] = i; last = std::max(last, id); }
        else { named[l.substr(1, equals - 1)] = i; }
    }
    const auto body = [&](size_t line) {
        const auto open = lines[line].find("!{"), close = lines[line].rfind('}');
        return open == std::string::npos || close == std::string::npos ? std::vector<std::string>{} : fields(std::string_view{lines[line]}.substr(open + 2, close - open - 2));
    };
    const auto node = [&](const std::string& ref) -> std::vector<std::string> {
        if (ref.size() < 2 || ref[0] != '!' || ref[1] < '0' || ref[1] > '9') { return {}; }
        const auto found = node_line.find(std::stoi(ref.substr(1)));
        return found != node_line.end() ? body(found->second) : std::vector<std::string>{};
    };
    const auto write = [&](const std::string& ref, const std::vector<std::string>& values) {
        std::string s = ref + " = !{";
        for (size_t i = 0; i < values.size(); ++i) { s += (i ? ", " : "") + values[i]; }
        lines[node_line.at(std::stoi(ref.substr(1)))] = s + "}";
    };
    std::vector<std::string> added{};
    const auto add = [&](const std::string& contents) { const auto ref = "!" + std::to_string(++last); added.push_back(ref + " = !{" + contents + "}"); return ref; };

    const auto model = named.find("dx.shaderModel"), entries = named.find("dx.entryPoints");
    if (model == named.end() || entries == named.end()) { return fail("no DXIL metadata"); }
    const auto version = node(body(model->second).at(0));
    if (version.size() != 3 || version[0] != "!\"ps\"" || version[1] != "i32 6" || version[2] != "i32 6") { return fail("not a 6.6 pixel shader"); }
    const auto entry_ref = body(entries->second).at(0);
    auto entry = node(entry_ref);
    if (entry.size() != 5) { return fail("unexpected entry point"); }

    // Which input is SV_Position (semantic kind 3).
    std::string position{};
    if (const auto signature = node(entry[2]); !signature.empty()) {
        for (const auto& input : node(signature[0])) {
            const auto e = node(input);
            if (e.size() > 3 && e[3] == "i8 3") { position = e[0]; }
        }
    }
    if (position.empty()) { return {std::string{text}, 0, nullptr}; }

    PatchResult result{};
    const auto prefix = "@dx.op.loadInput.f32(i32 4, " + position + ", i32 0, i8 ";
    std::vector<std::string> out{};
    const auto cb = "%dx.types.ResBind { i32 0, i32 0, i32 " + std::to_string(PATCH_SPACE) + ", i8 2 }, i32 0, i1 false)";
    for (const auto& l : lines) {
        if (l.find("@dx.op.viewID.") != l.npos) { return fail("already uses the view number"); }
        if (l.find("@dx.op.loadInput.f16(i32 4, " + position + ",") != l.npos) { return fail("reads its position in half precision"); }
        const auto call = l.find(prefix), equals = l.find(" = ");
        const char axis = call != l.npos ? l[call + prefix.size()] : '2';
        if (call == l.npos || equals == l.npos || (axis != '0' && axis != '1')) { out.push_back(l); continue; }
        const auto n = std::to_string(result.reads++), name = l.substr(0, equals), q = "  %qv" + n;
        // New values are named, so the numbers of the shader's own values stay in order.
        out.push_back(q + "p" + l.substr(equals));
        out.push_back(q + "v = call i32 @dx.op.viewID.i32(i32 138)");
        out.push_back(q + "i = icmp ne i32 %qv" + n + "v, 0");
        out.push_back(q + "b = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, " + cb);
        out.push_back(q + "h = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %qv" + n + "b, %dx.types.ResourceProperties { i32 13, i32 16 })");
        out.push_back(q + "c = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %qv" + n + "h, i32 0)");
        out.push_back(q + "s = extractvalue %dx.types.CBufRet.f32 %qv" + n + "c, " + axis);
        out.push_back(q + "o = extractvalue %dx.types.CBufRet.f32 %qv" + n + "c, " + (axis == '0' ? "2" : "3"));
        out.push_back(q + "m = fmul float %qv" + n + "p, %qv" + n + "s");
        out.push_back(q + "a = fadd float %qv" + n + "m, %qv" + n + "o");
        out.push_back(name + " = select i1 %qv" + n + "i, float %qv" + n + "a, float %qv" + n + "p");
    }
    if (result.reads == 0) { return {std::string{text}, 0, nullptr}; }

    // Declare the constant buffer.
    const auto constants = [&](size_t id) { return add("i32 " + std::to_string(id) + ", %qv.Constants* undef, !\"\", i32 " + std::to_string(PATCH_SPACE) + ", i32 0, i32 1, i32 16, null"); };
    if (entry[3] == "null") {
        const auto resources = add("null, null, " + add(constants(0)) + ", null");
        entry[3] = resources;
        added.push_back("!dx.resources = !{" + resources + "}");
    } else {
        auto resources = node(entry[3]);
        if (resources.size() != 4) { return fail("unexpected resources"); }
        auto buffers = node(resources[2]);
        const auto mine = constants(buffers.size());
        buffers.push_back(mine);
        if (resources[2] == "null") { resources[2] = add(mine); write(entry[3], resources); }
        else { write(resources[2], buffers); }
    }
    // Say that it reads the view number: bit 21 of the shader flags (property 0).
    constexpr uint64_t uses_view_id = 1ull << 21;
    auto properties = node(entry[4]);
    bool flagged{};
    for (size_t i = 0; i + 1 < properties.size(); i += 2) {
        if (properties[i] != "i32 0") { continue; }
        properties[i + 1] = "i64 " + std::to_string(std::stoull(properties[i + 1].substr(4)) | uses_view_id);
        flagged = true;
    }
    if (!flagged) { properties.insert(properties.begin(), {"i32 0", "i64 " + std::to_string(uses_view_id)}); }
    if (entry[4] == "null") {
        std::string all{};
        for (const auto& p : properties) { all += (all.empty() ? "" : ", ") + p; }
        entry[4] = add(all);
    } else { write(entry[4], properties); }
    write(entry_ref, entry);

    const std::pair<std::string_view, std::string_view> types[]{
        {"%qv.Constants", "type { <4 x float> }"}, {"%dx.types.Handle", "type { i8* }"}, {"%dx.types.ResBind", "type { i32, i32, i32, i8 }"},
        {"%dx.types.ResourceProperties", "type { i32, i32 }"}, {"%dx.types.CBufRet.f32", "type { float, float, float, float }"}};
    const std::pair<std::string_view, std::string_view> functions[]{
        {"i32 @dx.op.viewID.i32", "(i32)"}, {"%dx.types.Handle @dx.op.createHandleFromBinding", "(i32, %dx.types.ResBind, i32, i1)"},
        {"%dx.types.Handle @dx.op.annotateHandle", "(i32, %dx.types.Handle, %dx.types.ResourceProperties)"},
        {"%dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32", "(i32, %dx.types.Handle, i32)"}};
    const auto has = [&](const std::string& start) { for (const auto& l : lines) { if (l.starts_with(start)) { return true; } } return false; };
    for (const auto& l : out) {
        // The old record of what depends on the view number is wrong now. The assembler's passes make a new one.
        if (l.starts_with("!dx.viewIdState")) { continue; }
        // Metadata lines may have been rewritten since `out` was made.
        const bool numbered = l.size() > 1 && l[0] == '!' && l[1] >= '0' && l[1] <= '9' && l.find(" = ") != l.npos;
        result.text += numbered ? lines[node_line.at(std::stoi(l.substr(1)))] : l;
        result.text += '\n';
        if (l.starts_with("target triple")) {
            for (const auto& [name, type] : types) { if (!has(std::string{name} + " = type")) { result.text += std::string{name} + " = " + std::string{type} + "\n"; } }
        }
    }
    for (const auto& [name, arguments] : functions) {
        if (!has("declare " + std::string{name} + "(")) { result.text += "declare " + std::string{name} + std::string{arguments} + " nounwind readonly\n"; }
    }
    for (const auto& l : added) { result.text += l + "\n"; }
    return result;
}
} // namespace uevr::quad_views::dxil
