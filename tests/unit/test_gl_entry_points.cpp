// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gl_entry_points.h"

#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::gl::EntryPoint;
using helix::gl::resolve_entry_points;

namespace {

int g_fake_target = 0;

/// Resolves every name except the one in g_missing.
const char* g_missing = nullptr;
void* fake_get_proc(const char* name) {
    if (g_missing && std::strcmp(name, g_missing) == 0) {
        return nullptr;
    }
    return &g_fake_target;
}

} // namespace

TEST_CASE("resolve_entry_points fills every slot or none", "[gl_entry_points]") {
    void* a = nullptr;
    void* b = nullptr;
    void* c = nullptr;
    EntryPoint points[] = {{"glClear", &a}, {"glReadPixels", &b}, {"glViewport", &c}};

    g_missing = nullptr;
    CHECK(resolve_entry_points(points, 3, fake_get_proc).empty());
    CHECK(a == &g_fake_target);
    CHECK(c == &g_fake_target);

    g_missing = "glReadPixels";
    CHECK(resolve_entry_points(points, 3, fake_get_proc) ==
          std::vector<std::string>{"glReadPixels"});
    CHECK(a == nullptr);
    CHECK(b == nullptr);
    CHECK(c == nullptr);
    g_missing = nullptr;

    CHECK(resolve_entry_points(points, 3, nullptr).size() == 3);
    CHECK(b == nullptr);
}
