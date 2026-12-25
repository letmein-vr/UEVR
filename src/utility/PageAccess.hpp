#pragma once
// "May this memory be read, written, run?", without VirtualQuery's price. VirtualQuery finds the end of the whole region first and
// for that walks every page of it: for one pointer into the game's constants or its heap that is up to 0.1 ms, and the checks before
// each hooked object ask many times a frame. The system can also tell the protection of single pages, which costs the same however
// large the region is. It only does so for pages that are in memory now; for all others the answer is "ask VirtualQuery".
#include <windows.h>
#include <psapi.h>

#include <array>
#include <cstdint>
#include <optional>

namespace utility {
class PageAccess {
public:
    // The protection of all pages of the range when it is the same and plain; nothing: not known this way.
    static std::optional<DWORD> protection(uintptr_t address, size_t size) {
        if (address < 0x10000 || size == 0 || address + size < address) { return std::nullopt; }
        const auto first = address / PAGE, last = (address + size - 1) / PAGE;
        std::array<PSAPI_WORKING_SET_EX_INFORMATION, 4> pages{};
        const auto count = last - first + 1;
        if (count > pages.size()) { return std::nullopt; }
        for (size_t i = 0; i < count; ++i) { pages[i].VirtualAddress = reinterpret_cast<void*>((first + i) * PAGE); }
        if (!K32QueryWorkingSetEx(GetCurrentProcess(), pages.data(), DWORD(count * sizeof(pages[0])))) { return std::nullopt; }
        for (size_t i = 0; i < count; ++i) {
            const auto& page = pages[i].VirtualAttributes;
            if (!page.Valid || page.Win32Protection != pages[0].VirtualAttributes.Win32Protection) { return std::nullopt; }
        }
        const auto found = DWORD(pages[0].VirtualAttributes.Win32Protection);
        if ((found & (PAGE_GUARD | PAGE_NOACCESS)) != 0 || (found & 0xFF) == 0) { return std::nullopt; }
        return found & 0xFF;
    }

    // Yes, or nothing: then the ordinary way has to say it.
    static bool readable(uintptr_t address, size_t size) {
        const auto found = protection(address, size);
        return found && (*found & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    }
    static bool writable(uintptr_t address, size_t size) {
        const auto found = protection(address, size);
        return found && (*found & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    }
    static bool executable(uintptr_t address, size_t size) {
        const auto found = protection(address, size);
        return found && (*found & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    }

private:
    static constexpr uintptr_t PAGE = 4096;
};
} // namespace utility
