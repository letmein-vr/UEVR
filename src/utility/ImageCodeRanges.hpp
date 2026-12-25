#pragma once
// "Is this address code of the game's own program?", answered from memory after the first time.
// VirtualQuery walks the whole region to answer, and the game's code is one region of far more than 100 MB: asked several
// times for each texture the UI hooks look at, it took over a third of the render thread. The program itself is never
// unloaded and its code stays code, so the answer holds. Anything outside the program is not answered here.
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace utility {
class ImageCodeRanges {
public:
    explicit ImageCodeRanges(HMODULE image) : m_begin{reinterpret_cast<uintptr_t>(image)}, m_end{m_begin + size_of(image)} {}

    // True: readable, executable code of the program. False: not known to be, ask the ordinary way.
    bool contains(uintptr_t address, size_t size) {
        if (size == 0 || address < m_begin || address >= m_end || size > m_end - address) { return false; }
        if (known(address, size)) { return true; }
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) != sizeof(region) || region.State != MEM_COMMIT ||
            region.Type != MEM_IMAGE || reinterpret_cast<uintptr_t>(region.AllocationBase) != m_begin || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) { return false; }
        const auto protection = region.Protect & 0xFF;
        if (protection != PAGE_EXECUTE_READ && protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY) { return false; }
        const Range found{reinterpret_cast<uintptr_t>(region.BaseAddress), reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize};
        if (size > found.end - address) { return false; }
        std::scoped_lock _{m_mutex};
        if (const auto n = m_count.load(std::memory_order_relaxed); n < m_ranges.size() && !known(address, size)) {
            m_ranges[n] = found;
            m_count.store(n + 1, std::memory_order_release); // Filled in before anyone may look at it.
        }
        return true;
    }
    size_t count() const { return m_count.load(std::memory_order_acquire); }

    static ImageCodeRanges& program() { static ImageCodeRanges ranges{GetModuleHandleW(nullptr)}; return ranges; }

private:
    struct Range { uintptr_t begin{}, end{}; };
    static size_t size_of(HMODULE image) {
        const auto* const bytes = reinterpret_cast<const uint8_t*>(image);
        return reinterpret_cast<const IMAGE_NT_HEADERS*>(bytes + reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes)->e_lfanew)->OptionalHeader.SizeOfImage;
    }
    bool known(uintptr_t address, size_t size) const {
        for (size_t i = 0, n = count(); i < n; ++i) {
            if (address >= m_ranges[i].begin && address < m_ranges[i].end && size <= m_ranges[i].end - address) { return true; }
        }
        return false;
    }
    uintptr_t m_begin{}, m_end{};
    std::array<Range, 32> m_ranges{};
    std::atomic<size_t> m_count{};
    std::mutex m_mutex{};
};
} // namespace utility
