#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include <Windows.h>
#include <spdlog/spdlog.h>

#include <utility/Module.hpp>
#include <utility/Scan.hpp>

#include "UploadMemoryPolicy.hpp"

// Stalker 2 (UE5.5.4): the D3D12 upload allocator frees every block that was unused for 20 frames and has to create it again
// for the next burst of uploads. Creating and freeing these heaps stalls the thread that does it. This keeps the blocks while
// there is enough free memory. They are in system memory, not in video memory.
namespace vrmod {
class UploadMemory {
public:
    static UploadMemory& get() {
        // Never destroyed: the thread uses it until the process ends.
        static auto* instance = new UploadMemory{};
        return *instance;
    }

    void update(bool wanted) {
        m_wanted.store(wanted, std::memory_order_relaxed);

        if (wanted && !m_started.exchange(true)) {
            // Own thread: memory runs low during loading, when the engine does not tick.
            std::thread{[this] { watch(); }}.detach();
        }
    }

private:
    // mov rcx,[rsi+rax*8+allocators] / mov edx,20 / call clean-up
    static constexpr std::string_view call_signature{"48 8B 8C C6 ? ? ? ? BA 14 00 00 00 E8 ? ? ? ?"};
    static constexpr size_t frames_offset = 9;
    static constexpr size_t call_offset = 13;
    // The clean-up: (allocator, frames), first the small blocks, then the big ones at +0xC0.
    static constexpr std::string_view cleanup_signature{
        "56 57 53 48 83 EC 20 48 89 D6 48 89 CF 48 83 C1 20 E8 ? ? ? ? 48 8D 9F C0 00 00 00 48 89 D9 FF 15 ? ? ? ? 48 8D 8F E8 00 00 00"};

    static std::optional<uintptr_t> scan_unique(uintptr_t base, size_t size, std::string_view signature) {
        const auto match = utility::scan(base, size, std::string{signature});

        if (!match) {
            return std::nullopt;
        }

        const auto next = *match + 1;
        return utility::scan(next, base + size - next, std::string{signature}) ? std::nullopt : match;
    }

    static std::optional<uintptr_t> find_frames() {
        const auto executable = utility::get_executable();
        const auto base = reinterpret_cast<uintptr_t>(executable);
        const auto size = utility::get_module_size(executable).value_or(0);

        if (size == 0) {
            return std::nullopt;
        }

        const auto call = scan_unique(base, size, call_signature);
        const auto cleanup = scan_unique(base, size, cleanup_signature);

        if (!call || !cleanup || utility::calculate_absolute(*call + call_offset + 1) != *cleanup) {
            return std::nullopt;
        }

        return *call + frames_offset;
    }

    static bool write(uintptr_t address, uint32_t frames) {
        // The game can be running this instruction. A write inside one 8 byte word is never seen half done.
        if ((address & 7) > 4) {
            return false;
        }

        DWORD old_protect{};

        if (!VirtualProtect(reinterpret_cast<void*>(address), sizeof(frames), PAGE_EXECUTE_READWRITE, &old_protect)) {
            return false;
        }

        *reinterpret_cast<volatile uint32_t*>(address) = frames;
        VirtualProtect(reinterpret_cast<void*>(address), sizeof(frames), old_protect, &old_protect);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(address), sizeof(frames));
        return true;
    }

    void watch() {
        SetThreadDescription(GetCurrentThread(), L"UEVR upload memory");

        std::optional<uintptr_t> address{};

        try {
            address = find_frames();
        } catch (...) {
        }

        if (!address) {
            SPDLOG_WARN("[UploadMemory] Clean-up of the upload blocks not found, left as it is");
            return;
        }

        SPDLOG_INFO("[UploadMemory] Found the clean-up of the upload blocks at {:x}", *address);

        for (auto current = upload_memory::game_frames;; std::this_thread::sleep_for(std::chrono::seconds{1})) {
            MEMORYSTATUSEX status{};
            status.dwLength = sizeof(status);
            const auto free_bytes = GlobalMemoryStatusEx(&status) ? (std::min)(status.ullAvailPhys, status.ullAvailPageFile) : 0;
            const auto frames = upload_memory::choose_frames(current, free_bytes, m_wanted.load(std::memory_order_relaxed));

            if (frames == current) {
                continue;
            }

            if (!write(*address, frames)) {
                SPDLOG_ERROR("[UploadMemory] Could not change the clean-up of the upload blocks");
                return;
            }

            current = frames;
            SPDLOG_INFO("[UploadMemory] Unused upload blocks are {} ({} MB of memory free)",
                frames == upload_memory::keep_frames ? "kept" : "freed after 20 frames", free_bytes / (1024 * 1024));
        }
    }

    std::atomic_bool m_wanted{};
    std::atomic_bool m_started{};
};
}
