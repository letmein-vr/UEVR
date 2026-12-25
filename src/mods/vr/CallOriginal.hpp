#pragma once
// Runs the game's own function behind one of our hooks without a lock around it. safetyhook's call() holds the hook's mutex until
// the function returns: work the game spreads over many threads then goes through one after the other, and the render thread waits.
// Only for hooks that stay in place until the program ends.
#include <safetyhook.hpp>

namespace uevr::quad_views {
template <typename Ret = void, typename... Args>
Ret call_original(const safetyhook::InlineHook& hook, Args... args) {
    // Empty for the moment between a hook going live and its variable being set; call() skips the function then, too.
    const auto original = hook.trampoline().address();
    return original != 0 ? reinterpret_cast<Ret (*)(Args...)>(original)(args...) : Ret();
}
} // namespace uevr::quad_views
