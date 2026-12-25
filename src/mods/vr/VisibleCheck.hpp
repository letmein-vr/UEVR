#pragma once
// "Can the player see this?" is asked for every person and many of their parts, several times a frame, and each time the game works
// out the whole camera anew, 22 KB of code, for the same answer. Here the answer is kept while the camera and the window are the
// same to the last bit, and never into the next frame. The same goes for "where on the screen is this person's head", which the
// animations ask. Only these two calls are changed; everybody else gets the game's function.
#include <atomic>
#include <vector>

#include <Windows.h>
#include <safetyhook.hpp>
#include <spdlog/spdlog.h>
#include <sdk/FProperty.hpp>
#include <sdk/UClass.hpp>
#include <sdk/UObject.hpp>

#include "SameCamera.hpp"

namespace uevr::quad_views {
class VisibleCheck {
public:
    static void install(std::span<uint8_t> code) {
        const auto calls = SameCamera::find_calls(code);
        if (!calls) { SPDLOG_INFO("[VisibleCheck] Not found: left as the game does it"); return; }
        s_calls = {code.data() + calls->visible, code.data() + calls->on_screen};
        s_waiting.store(true, std::memory_order_release); // The main thread changes them itself, between two frames: only it runs them.
    }

    static void new_frame() { // The game's main thread, before each frame.
        s_thread = GetCurrentThreadId();
        if (s_waiting.load(std::memory_order_acquire)) {
            s_waiting.store(false, std::memory_order_relaxed);
            const bool both = change(s_calls[0]) & change(s_calls[1]);
            SPDLOG_INFO("[VisibleCheck] {}", both ? "One camera for all checks of a frame" : "Could not change the game's calls");
        }
        s_same.new_frame();
        ++s_frames;
        if (g_report.exchange(false)) {
            SPDLOG_INFO("[VisibleCheck] {} frames: {:.1f} asked, {:.1f} worked out a frame; checked {}, different {}, by at most {:.3g}; {} from other threads", s_frames, double(s_asked) / double(s_frames),
                double(s_made) / double(s_frames), s_checked, s_different, s_most, s_elsewhere.exchange(0));
            s_frames = 0; s_asked = 0; s_made = 0; s_checked = 0; s_different = 0; s_most = 0.0;
        }
    }

    static inline std::atomic<bool> g_keep{true};   // For tests: off is as without us.
    static inline std::atomic<bool> g_check{false}; // Work every answer out and compare.
    static inline std::atomic<bool> g_report{};

private:
    static bool change(uint8_t* call) {
        auto near_by = safetyhook::Allocator::global()->allocate_near({call}, 16);
        if (!near_by) { return false; }
        static std::vector<safetyhook::Allocation> kept{};
        kept.push_back(std::move(*near_by));
        uint8_t* const jump = kept.back().data(); // jmp [rip+0], then the address.
        const uint8_t jump_bytes[]{0xFF, 0x25, 0, 0, 0, 0};
        const auto target = reinterpret_cast<uintptr_t>(&answer);
        const auto bytes = SameCamera::call_to(reinterpret_cast<uintptr_t>(call), reinterpret_cast<uintptr_t>(jump));
        DWORD protection{};
        if (!bytes || !VirtualProtect(jump, 16, PAGE_EXECUTE_READWRITE, &protection)) { return false; }
        std::memcpy(jump, jump_bytes, 6); std::memcpy(jump + 6, &target, 8);
        if (!VirtualProtect(call, 6, PAGE_EXECUTE_READWRITE, &protection)) { return false; }
        std::memcpy(call, bytes->data(), 6);
        VirtualProtect(call, 6, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), call, 6);
        return true;
    }

    using Function = uint8_t (*)(uint8_t*, void*, void*, int32_t);

    static uint8_t answer(uint8_t* player, void* window, void* out, int32_t eye) {
        const auto game = (*reinterpret_cast<Function* const*>(player))[0x378 / 8];
        if (!g_keep.load(std::memory_order_relaxed) || window == nullptr) { return game(player, window, out, eye); }
        if (GetCurrentThreadId() != s_thread) {
            s_elsewhere.fetch_add(1, std::memory_order_relaxed);
            return game(player, window, out, eye);
        }
        ++s_asked;
        SameCamera::Asked asked{};
        if (!ask(player, window, asked)) { ++s_made; return game(player, window, out, eye); }
        if (const auto known = s_same.find(asked, out)) {
            if (!g_check.load(std::memory_order_relaxed)) { return *known; }
            alignas(16) std::array<uint8_t, SameCamera::ANSWER + 40> kept{};
            std::memcpy(kept.data(), out, SameCamera::ANSWER);
            const auto result = game(player, window, out, eye);
            const auto difference = result == *known ? SameCamera::difference(kept.data(), out) : 1e9;
            ++s_checked; s_different += difference != 0.0; s_most = (std::max)(s_most, difference);
            return result;
        }
        ++s_made;
        const auto result = game(player, window, out, eye);
        s_same.keep(asked, out, result);
        return result;
    }

    static bool ask(uint8_t* player, void* window, SameCamera::Asked& asked) {
        // Where these are kept comes from the game's own descriptions, once.
        static const auto controller_at = place(reinterpret_cast<sdk::UObject*>(player), L"PlayerController");
        if (controller_at <= 0) { return false; }
        auto* const controller = *reinterpret_cast<uint8_t**>(player + controller_at);
        if (controller == nullptr) { return false; }
        static const auto camera_at = place(reinterpret_cast<sdk::UObject*>(controller), L"PlayerCameraManager");
        if (camera_at <= 0) { return false; }
        auto* const camera = *reinterpret_cast<uint8_t**>(controller + camera_at);
        if (camera == nullptr) { return false; }
        static const auto view_at = place(reinterpret_cast<sdk::UObject*>(camera), L"CameraCachePrivate");
        if (view_at <= 0) { return false; }
        asked.player = player; asked.window = window; asked.controller = controller; asked.camera = camera;
        using Size = std::array<int32_t, 2>* (*)(void*, std::array<int32_t, 2>*);
        (*reinterpret_cast<Size* const*>(window))[40 / 8](window, &asked.size);
        std::memcpy(asked.part.data(), player + 128, sizeof(asked.part));
        std::memcpy(asked.view.data(), camera + view_at + 16, sizeof(asked.view)); // After the time it was made.
        return true;
    }

    static int32_t place(sdk::UObject* object, const wchar_t* name) {
        const auto type = object->get_class();
        const auto property = type != nullptr ? type->find_property(name) : nullptr;
        const auto at = property != nullptr ? property->get_offset() : 0;
        SPDLOG_INFO("[VisibleCheck] {} at {}", utility::narrow(name), at);
        return at;
    }

    static inline std::array<uint8_t*, 2> s_calls{};
    static inline std::atomic<bool> s_waiting{};
    static inline SameCamera s_same{};
    static inline DWORD s_thread{};
    static inline uint64_t s_frames{}, s_asked{}, s_made{}, s_checked{}, s_different{};
    static inline double s_most{};
    static inline std::atomic<uint64_t> s_elsewhere{};
};
} // namespace uevr::quad_views
