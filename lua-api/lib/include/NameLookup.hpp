#pragma once
// What a name means for a class, by the text just as Lua holds it. Scripts read some hundred properties a frame, and each read turned the
// name into wide text and looked that up twice, with a copy made each time. The real lookups behind this already keep their answers for
// good, so keeping them here as well changes nothing but the time. For names a slot cannot hold, the caller asks the real ones.
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

namespace lua::utility {
template <typename Answer, size_t Slots = 2048>
class NameLookup {
    static_assert((Slots & (Slots - 1)) == 0);
public:
    static constexpr size_t LONGEST = 47;

    static bool fits(const void* owner, std::string_view name) {
        if (owner == nullptr || name.empty() || name.size() > LONGEST) { return false; }
        for (const char c : name) { if (static_cast<unsigned char>(c) >= 0x80 || c == 0) { return false; } }
        return true;
    }

    // find: Answer(std::wstring_view). Only for names that fit.
    template <typename Find>
    const Answer& get(const void* owner, std::string_view name, Find&& find) {
        auto& slot = (*m_slots)[place(owner, name)];
        if (slot.owner == owner && slot.size == name.size() && std::memcmp(slot.text, name.data(), name.size()) == 0) { return slot.answer; }
        wchar_t wide[LONGEST + 1];
        for (size_t i = 0; i < name.size(); ++i) { wide[i] = static_cast<wchar_t>(name[i]); }
        wide[name.size()] = 0;
        // Asked before the slot is touched: if it throws, the slot still holds what it held.
        const Answer answer = find(static_cast<const wchar_t*>(wide));
        slot.owner = owner;
        slot.size = static_cast<uint8_t>(name.size());
        std::memcpy(slot.text, name.data(), name.size());
        slot.answer = answer;
        return slot.answer;
    }

private:
    struct Slot { const void* owner{}; Answer answer{}; uint8_t size{}; char text[LONGEST]{}; };
    static size_t place(const void* owner, std::string_view name) {
        uint64_t h = reinterpret_cast<uintptr_t>(owner) >> 4;
        for (const char c : name) { h = (h ^ static_cast<unsigned char>(c)) * 0x100000001B3ull; }
        return static_cast<size_t>(h ^ (h >> 29)) & (Slots - 1);
    }
    std::unique_ptr<std::array<Slot, Slots>> m_slots{std::make_unique<std::array<Slot, Slots>>()};
};
} // namespace lua::utility
