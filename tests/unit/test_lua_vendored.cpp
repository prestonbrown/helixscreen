// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "lua_include.h"

#include "../catch_amalgamated.hpp"

// Only a C++ build of Lua runs this destructor; a C build longjmps past it.
TEST_CASE("a Lua error unwinds C++ destructors in a C function", "[lua]") {
    static int destroyed = 0;
    struct Probe {
        ~Probe() {
            ++destroyed;
        }
    };
    destroyed = 0;

    lua_State* L = luaL_newstate();
    lua_pushcfunction(L, [](lua_State* s) -> int {
        Probe p;
        return luaL_error(s, "raised");
    });
    CHECK(lua_pcall(L, 0, 0, 0) == LUA_ERRRUN);
    CHECK(destroyed == 1);
    lua_close(L);
}

#endif // HELIX_HAS_PLUGINS
