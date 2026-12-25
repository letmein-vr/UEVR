#pragma once
// Only for measuring: which script lines the interpreter spends its instructions on. Off unless the test command `lua_lines 1` turns
// it on; `lua_lines 0` writes the list to the log.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <sol/sol.hpp>

namespace uevr {
class ScriptLines {
public:
    static inline std::atomic<bool> g_on{};

    // Once a frame, before the script's first function. Returns the list when it was just turned off.
    static std::string frame(lua_State* lua) {
        const bool on = g_on.load(std::memory_order_relaxed);
        if (on) { ++s_frames; }
        if (on == s_on) { return {}; }
        s_on = on;
        if (on) { s_lines.clear(); s_functions.clear(); s_all = 0; s_frames = 1; lua_sethook(lua, &count, LUA_MASKCOUNT, EVERY); return {}; }
        lua_sethook(lua, nullptr, 0, 0);
        std::string out = std::to_string(s_all * EVERY / (std::max)(uint64_t{1}, s_frames)) + " instructions a frame over " + std::to_string(s_frames) + " frames\nLINES\n" + list(s_lines);
        return out + "FUNCTIONS\n" + list(s_functions);
    }

private:
    static constexpr int EVERY = 101;
    using Counts = std::unordered_map<std::string, uint64_t>;
    static void count(lua_State* lua, lua_Debug* at) {
        if (lua_getinfo(lua, "Sl", at) == 0) { return; }
        std::string name = at->short_src;
        if (const auto slash = name.find_last_of("/\\"); slash != name.npos) { name.erase(0, slash + 1); }
        ++s_lines[name + ":" + std::to_string(at->currentline)];
        ++s_functions[name + ":" + std::to_string(at->linedefined)];
        ++s_all;
    }
    static std::string list(const Counts& counts) {
        std::vector<std::pair<uint64_t, std::string>> sorted;
        for (const auto& [name, n] : counts) { sorted.emplace_back(n, name); }
        std::sort(sorted.rbegin(), sorted.rend());
        std::string out;
        for (size_t i = 0; i < sorted.size() && i < 60; ++i) { out += std::to_string(sorted[i].first * EVERY / (std::max)(uint64_t{1}, s_frames)) + "  " + sorted[i].second + "\n"; }
        return out;
    }
    static inline bool s_on{};
    static inline uint64_t s_frames{}, s_all{};
    static inline Counts s_lines{}, s_functions{};
};
} // namespace uevr
