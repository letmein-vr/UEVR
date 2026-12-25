#pragma once
// Injected early, the mod sleeps until Stalker 2 opens its main menu, which it does only after its shaders are done and the
// "press any key" screen is passed. Until then it only reads: the game's list of objects is searched for the menu's own view.
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace uevr::menu_wait {
// FName::ToString, where it reads the table of names; and a function that looks an object up by its number.
inline constexpr std::array<int16_t, 34> NAMES{0x89, 0xF8, 0xC1, 0xE8, 0x10, 0x48, 0x8D, 0x0D, -1, -1, -1, -1, 0x48, 0x8B, 0x44, 0xC1, 0x10,
    0x0F, 0xB7, 0xCF, 0x48, 0x8D, 0x3C, 0x48, 0x48, 0x83, 0xC7, 0x02, 0x0F, 0xB7, 0x47, 0xFE, 0x89, 0xC3};
inline constexpr std::array<int16_t, 60> OBJECTS{0x3B, 0x05, -1, -1, -1, -1, 0x0F, 0x8E, -1, -1, -1, -1, 0x31, 0xDB, 0x48, 0x89, 0xF9, 0x48, 0x89, 0xF2, 0x45, 0x31, 0xC0,
    0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0x96, 0xE8, 0x04, 0x00, 0x00, 0x8B, 0x42, 0x0C, 0x39, 0x05, -1, -1, -1, -1, 0x7E, 0x18, 0x0F, 0xB7, 0xC8,
    0x4C, 0x8B, 0x05, -1, -1, -1, -1, 0xC1, 0xE8, 0x10, 0x48};

struct Lists { uintptr_t names{}, count{}, chunks{}; }; // Where the name blocks, the number of objects and the list of object chunks are.
// The compiler left several copies of both. All must name the same places.
inline std::optional<Lists> find_lists(std::span<const uint8_t> code, uintptr_t address) {
    Lists lists{};
    bool agree = true;
    const auto each = [&](const auto& pattern, auto&& found) {
        for (size_t i = 0; i + pattern.size() <= code.size(); ++i) {
            const auto* const hit = static_cast<const uint8_t*>(std::memchr(code.data() + i, pattern[0], code.size() - pattern.size() + 1 - i));
            if (hit == nullptr) { return; }
            i = size_t(hit - code.data());
            bool same = true;
            for (size_t k = 1; k < pattern.size() && same; ++k) { same = pattern[k] < 0 || hit[k] == uint8_t(pattern[k]); }
            if (same) { found(i); }
        }
    };
    const auto take = [&](uintptr_t& place, size_t at) {
        int32_t offset{};
        std::memcpy(&offset, code.data() + at, 4);
        const auto target = address + at + 4 + offset;
        agree &= place == 0 || place == target;
        place = target;
    };
    each(NAMES, [&](size_t at) { take(lists.names, at + 8); });
    each(OBJECTS, [&](size_t at) { take(lists.count, at + 40); take(lists.chunks, at + 52); });
    if (!agree || lists.names == 0 || lists.count == 0) { return std::nullopt; }
    lists.names += 0x10;
    return lists;
}

struct Seen { bool readable{}, menu{}, menu_level{}, level{}; };
// `read(address, to, size)`: false when that memory is not there. Objects come and go while this runs; a wrong one only lacks a known name.
template <typename Read> Seen look(const Lists& lists, Read&& read) {
    constexpr uint32_t PER_CHUNK = 65536, ITEM = 24, MOST = 4'000'000;
    Seen seen{};
    int32_t count{};
    uintptr_t chunks{};
    if (!read(lists.count, &count, 4) || !read(lists.chunks, &chunks, 8) || count <= 0 || uint32_t(count) > MOST || chunks == 0) { return seen; }
    const auto name = [&](uint32_t id) {
        uintptr_t block{}; uint16_t head{}; std::string text{};
        if (!read(lists.names + (id >> 16) * 8, &block, 8) || block == 0 || !read(block + (id & 0xFFFF) * 2, &head, 2) || (head & 1) != 0) { return text; }
        text.resize(head >> 6);
        if (!read(block + (id & 0xFFFF) * 2 + 2, text.data(), text.size())) { text.clear(); }
        return text;
    };
    enum class Kind { OTHER, VIEW, LEVEL };
    std::unordered_map<uintptr_t, Kind> kinds{}; // By class. Not kept: a class can go and its place be used again.
    size_t named{};
    uintptr_t chunk{};
    for (uint32_t i = 0; i < uint32_t(count); ++i) {
        uintptr_t object{};
        if (i % PER_CHUNK == 0) { if (!read(chunks + (i / PER_CHUNK) * 8, &chunk, 8) || chunk == 0) { i |= PER_CHUNK - 1; continue; } }
        if (!read(chunk + (i % PER_CHUNK) * ITEM, &object, 8) || object == 0) { continue; }
        struct { uintptr_t type; uint32_t name, number; } head{};
        if (!read(object + 0x10, &head, sizeof(head)) || head.type == 0) { continue; }
        auto kind = kinds.find(head.type);
        if (kind == kinds.end()) {
            uint32_t id{};
            const auto text = read(head.type + 0x18, &id, 4) ? name(id) : std::string{};
            named += !text.empty();
            kind = kinds.emplace(head.type, text == "W_StartMenuMainView_C" ? Kind::VIEW : text == "World" ? Kind::LEVEL : Kind::OTHER).first;
        }
        if (kind->second == Kind::OTHER) { continue; }
        const auto own = name(head.name);
        if (own.starts_with("Default__")) { continue; } // The class's pattern for new ones, not a view on the screen.
        if (kind->second == Kind::VIEW) { seen.menu = true; }
        else { seen.level = true; seen.menu_level |= own == "MainMenuMap"; }
    }
    seen.readable = named > 100; // Otherwise these are not the lists they are taken for.
    return seen;
}

inline constexpr double SETTLE = 2, OLD_WAIT = 105, IN_GAME = 180; // Seconds: after the menu opens; since the game started, when it cannot be seen; same, when a save is already open.
// Why to start now, or nothing yet. `menu_for`: seconds the menu has been open. `age`: seconds since the game started.
inline const char* reason(const Seen& seen, double menu_for, double age, bool ever_readable) {
    if (seen.menu && menu_for >= SETTLE) { return "the main menu is open"; }
    if (seen.readable && seen.level && !seen.menu_level && age >= IN_GAME) { return "the game is past its main menu"; }
    if (!ever_readable && age >= OLD_WAIT) { return "the main menu cannot be recognised in this version of the game, so after a fixed time"; }
    return nullptr;
}
}
