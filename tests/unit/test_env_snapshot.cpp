// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: cases for the test harness's own environment snapshot
// (tests/test_helpers/env_snapshot.h); there is no shipped header to include.
#include "test_helpers/env_snapshot.h"
#include "test_helpers/scoped_env.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::env_changed;
using helix::test::env_name;
using helix::test::env_restore;
using helix::test::env_snapshot;

namespace {

using Entries = std::vector<std::string>;

std::string value_of(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string("<unset>");
}

} // namespace

TEST_CASE("env_changed names a changed value, a made variable and an unset one",
          "[isolation][env]") {
    // Entries as env_snapshot() sorts them.
    CHECK(env_changed({"A=1", "AB=2", "B=3", "C=4"}, {"A=9", "AB=2", "B=3"}) == Entries{"A", "C"});
    CHECK(env_changed({"A=1", "B=3"}, {"A=1", "B=3", "NEW=5", "a_b=6"}) == Entries{"NEW", "a_b"});
    CHECK(env_changed({}, {}).empty());
    CHECK(env_changed({}, {"X=1"}) == Entries{"X"});
    CHECK(env_changed({"X=1"}, {}) == Entries{"X"});
}

TEST_CASE("env_changed tells a variable from one whose name extends it", "[isolation][env]") {
    // A digit sorts below '=', so "A2" sorts before "A". The walk follows the
    // sorted order, whatever it is.
    CHECK(env_changed({"A1=1", "A2=3", "A=2"}, {"A1=1", "A2=3", "A=9"}) == Entries{"A"});
    CHECK(env_changed({"A=1", "AB=2"}, {"AB=2"}) == Entries{"A"});
    CHECK(env_changed({"AB=2"}, {"A=1", "AB=2"}) == Entries{"A"});
    CHECK(env_changed({"A=1", "AB=2", "ABC=3"}, {"AB=9", "ABC=3"}) == Entries{"A", "AB"});
    CHECK(env_name("HOME=/root") == "HOME");
}

TEST_CASE("env_restore puts back what a case changed, made and unset", "[isolation][env]") {
    const char* changed_name = "HELIX_ENV_SNAPSHOT_CHANGED";
    const char* unset_name = "HELIX_ENV_SNAPSHOT_UNSET";
    const char* kept_name = "HELIX_ENV_SNAPSHOT_KEPT";
    const char* made_name = "HELIX_ENV_SNAPSHOT_MADE";
    helix::ScopedEnv changed(changed_name, "1");
    helix::ScopedEnv unset(unset_name, "2");
    helix::ScopedEnv kept(kept_name, "3");
    helix::ScopedEnv made(made_name);
    const Entries before = env_snapshot();
    REQUIRE(value_of(changed_name) == "1");

    setenv(changed_name, "9", 1);
    unsetenv(unset_name);
    setenv(made_name, "x", 1);
    REQUIRE(env_changed(before, env_snapshot()) == Entries{changed_name, made_name, unset_name});

    env_restore(before, env_snapshot());

    CHECK(value_of(changed_name) == "1");
    CHECK(value_of(unset_name) == "2");
    CHECK(value_of(kept_name) == "3");
    CHECK(value_of(made_name) == "<unset>");
    CHECK(env_changed(before, env_snapshot()).empty());
}
