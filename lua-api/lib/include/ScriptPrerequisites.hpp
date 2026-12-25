#pragma once

#include <sol/sol.hpp>

#include <lstate.h> // weird include order because of sol
#include <lgc.h>

#include <uevr/API.hpp>

// Input sources are opaque tokens, not addresses to dereference. In particular,
// OpenXR's zero-valued left-hand token is preserved as Lua light userdata.
inline UEVR_InputSourceHandle sol_lua_get(sol::types<UEVR_InputSourceHandle>, lua_State* l, int index, sol::stack::record& tracking) {
    if (lua_type(l, index) == LUA_TLIGHTUSERDATA) {
        tracking.use(1);
        return static_cast<UEVR_InputSourceHandle>(lua_touserdata(l, index));
    }
    return sol::stack::unqualified_getter<UEVR_InputSourceHandle>::get(l, index, tracking);
}

namespace detail {
template<typename T>
concept CacheablePointer = std::is_base_of_v<uevr::API::UObject, T> || std::is_base_of_v<uevr::API::UObjectHook::MotionControllerState, T>;

constexpr uintptr_t FAKE_OBJECT_ADDR = 12345;
}

// Object pooling for UObject based pointers using a specialization for sol_lua_push
// Runs for every object a script reads or is given, hence with Lua's own functions: no text is made or looked up.
template<detail::CacheablePointer T>
int sol_lua_push(sol::types<T*>, lua_State* l, T* obj) {
    if (obj == nullptr) {
        return sol::stack::push(l, sol::nil);
    }

    using Tag = sol::detail::as_pointer_tag<std::remove_pointer_t<T>>;

    if ((uintptr_t)obj == detail::FAKE_OBJECT_ADDR) {
        return sol::stack::push<Tag>(l, obj);
    }

    // The weak table of this type's objects, from the registry by the address of `KEY`.
    static const char KEY{};

    if (lua_rawgetp(l, LUA_REGISTRYINDEX, &KEY) != LUA_TTABLE) {
        lua_pop(l, 1);
        const auto name = std::string{"_sol_lua_push_objects_"} + T::internal_name().data();

        if (lua_getglobal(l, name.c_str()) != LUA_TTABLE) {
            lua_pop(l, 1);
            return sol::stack::push<Tag>(l, obj);
        }

        lua_pushvalue(l, -1);
        lua_rawsetp(l, LUA_REGISTRYINDEX, &KEY);
    }

    if (lua_rawgeti(l, -1, (lua_Integer)obj) != LUA_TNIL) {
        lua_remove(l, -2);
        // renew the reference so it doesn't get collected
        // had to dig deep in the lua source to figure out this nonsense
        auto g = G(l);
        auto tv = s2v(l->top - 1);
        auto& gc = tv->value_.gc;
        resetbits(gc->marked, bitmask(BLACKBIT) | WHITEBITS); // "touches" the object, marking it gray. lowers the insane GC frequency on our weak table

        return 1;
    }

    lua_pop(l, 1);
    const auto pushed = sol::stack::push<Tag>(l, obj);

    // keep a weak reference to the object for caching
    lua_pushvalue(l, -1);
    lua_rawseti(l, -2 - pushed, (lua_Integer)obj);
    lua_remove(l, -1 - pushed);

    return pushed;
}
