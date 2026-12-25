// dllmain
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>

#include <utility/Thread.hpp>

#include "Framework.hpp"
#include "mods/GameSpecific.hpp"
#include "mods/vr/MenuWait.hpp"
#include "render/RenderDocCaptureService.hpp"
#include "render/RenderDocDxgiProofHooks.hpp"

namespace {

// When launched through UEVRRenderDocLauncher.exe in the suspended-launch path,
// the launcher waits on a named event before resuming the game's main thread.
// Signal it once UEVR's early RenderDoc bootstrap + Framework construction have
// completed so RenderDoc is resident before the game creates D3D12/DXGI objects.
void signal_renderdoc_launcher_ready() {
    wchar_t event_name[256]{};
    const DWORD len = GetEnvironmentVariableW(
        L"UEVR_RENDERDOC_READY_EVENT",
        event_name,
        static_cast<DWORD>(std::size(event_name)));
    if (len == 0 || len >= std::size(event_name)) {
        return;
    }

    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name);
    if (event == nullptr) {
        spdlog::warn("[RenderDoc] launcher ready event could not be opened");
        return;
    }

    SetEvent(event);
    CloseHandle(event);
    spdlog::info("[RenderDoc] launcher ready event signaled");
}

// False when that memory is not there (any more).
bool read_memory(uintptr_t from, void* to, size_t size) {
    __try {
        std::memcpy(to, reinterpret_cast<const void*>(from), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

double seconds_since_game_start() {
    FILETIME created{}, other{}, now{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &other, &other, &other)) { return 1e9; }
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return double(ticks(now) - ticks(created)) * 1e-7;
}

// Stalker 2 only: see MenuWait.hpp. Nothing of the mod exists yet, not even its log, and nothing in the game is changed.
std::string wait_for_main_menu() {
    wchar_t path[MAX_PATH * 2]{};
    if (GetModuleFileNameW(nullptr, path, DWORD(std::size(path))) == 0 || !uevr::games::is_stalker2_executable_path(path)) { return {}; }
    namespace menu_wait = uevr::menu_wait;
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto* const section = IMAGE_FIRST_SECTION(headers); // The code.
    const auto lists = menu_wait::find_lists({reinterpret_cast<const uint8_t*>(base + section->VirtualAddress), section->Misc.VirtualSize}, base + section->VirtualAddress);
    const auto began = seconds_since_game_start();
    double opened{-1};
    bool ever_readable{};
    while (true) {
        const auto seen = lists ? menu_wait::look(*lists, read_memory) : menu_wait::Seen{};
        const auto age = seconds_since_game_start();
        ever_readable |= seen.readable;
        opened = !seen.menu ? -1 : opened < 0 ? age : opened;
        if (const auto* const why = menu_wait::reason(seen, age - opened, age, ever_readable)) {
            char text[256]{};
            std::snprintf(text, sizeof(text), "[MenuWait] Injected %.1f s after the game started, begun at %.1f s: %s", began, age, why);
            return text;
        }
        Sleep(400);
    }
}

} // namespace

void startup_thread(HMODULE poc_module) {
    // Optional earliest-possible RenderDoc bootstrap, before Framework
    // construction, so RenderDoc's hook stack is refreshed before UEVR's first
    // D3D12 prehook. Gated behind UEVR_RENDERDOC_BOOTSTRAP=1 (set by the
    // RenderDoc launcher). No-op for normal injection.
    if (uevr::renderdoc_capture::env_truthy_w(L"UEVR_RENDERDOC_BOOTSTRAP")) {
        const auto renderdoc_bootstrap = uevr::renderdoc_capture::bootstrap(
            uevr::renderdoc_capture::env_truthy_w(L"UEVR_LOAD_RENDERDOC_DLL"));
        if (renderdoc_bootstrap.api_loaded) {
            uevr::renderdoc_capture::refresh_hooks();
        }
        uevr::renderdoc_dxgi_proof::install();
    }

    const auto waited = wait_for_main_menu();
    g_framework = std::make_unique<Framework>(poc_module);
    if (!waited.empty()) { spdlog::info(waited); }
    signal_renderdoc_launcher_ready();
}

BOOL APIENTRY DllMain(HANDLE handle, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)startup_thread, handle, 0, nullptr);
    }

    // The game is exiting (reserved != nullptr: ExitProcess, not FreeLibrary). Its other threads are already gone,
    // so tearing the framework down from the CRT's static destructors releases D3D objects into a driver that
    // waits on those threads forever (TEKKEN 8 Demo stayed in ~TextureContext -> dxgi -> Intel driver after quitting).
    // The OS reclaims everything anyway: leave the framework alone.
    if (reason == DLL_PROCESS_DETACH && reserved != nullptr) {
        (void)g_framework.release();
    }

    return TRUE;
}