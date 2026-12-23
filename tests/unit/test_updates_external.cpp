// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The in-app update gates: the firmware flag, and whether install.sh could write the
// install at all (writable parent, writable root, or root obtainable).

#include "app_globals.h"
#include "env_knobs.h"
#include "platform_info.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

TEST_CASE("env_truthy takes only 1, true, yes and on", "[update][external][env]") {
    struct Row {
        const char* value;
        bool truthy;
    };
    const Row rows[] = {
        {"1", true},
        {"true", true},
        {"TRUE", true},
        {"True", true},
        {"yes", true},
        {"YES", true},
        {"on", true},
        {"ON", true},
        // helixscreen.env may carry a stray space.
        {"  1  ", true},
        {"\ttrue\n", true},
        {nullptr, false},
        {"", false},
        {"0", false},
        {"false", false},
        {"no", false},
        {"off", false},
        {"2", false},
        {"10", false},
        {"1abc", false},
        {"y", false},
        {"enabled", false},
        {"   ", false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.value);
        CHECK(helix::env_truthy(row.value) == row.truthy);
    }
}

TEST_CASE("compute_updates_externally_managed: explicit flag beats the platform default",
          "[update][external]") {
    struct Row {
        const char* flag;
        bool platform_default;
        bool managed;
    };
    // A falsy flag force-enables self-update where the platform defaults to managed.
    // Blank is absent, not falsy: a stray space must not re-enable self-update.
    const Row rows[] = {
        {"1", false, true},      {"true", false, true}, {"yes", false, true},
        {"on", false, true},     {"0", true, false},    {"no", true, false},
        {"false", true, false},  {nullptr, true, true}, {"", true, true},
        {nullptr, false, false}, {"", false, false},    {" ", true, true},
        {"   ", true, true},     {"\t", true, true},    {" ", false, false},
        {" 1 ", false, true},    {" 0 ", true, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.flag, row.platform_default);
        CHECK(compute_updates_externally_managed(row.flag, row.platform_default) == row.managed);
    }
}

TEST_CASE("compute_self_update_supported follows what install.sh can write", "[update][external]") {
    namespace fs = std::filesystem;
    // An unresolvable layout (bind-mounted binary) is left to the installer's fallbacks.
    CHECK(compute_self_update_supported("", /*can_escalate=*/false));
    CHECK(compute_self_update_supported("", /*can_escalate=*/true));

    enum class Root { Absent, Writable, ReadOnly };
    struct Row {
        const char* name;
        bool parent_writable;
        Root root;
        bool can_escalate;
        bool supported;
    };
    const Row rows[] = {
        // A writable parent takes the atomic swap.
        {"writable parent", true, Root::Absent, false, true},
        {"writable parent, can escalate", true, Root::Absent, true, true},
        {"read-only parent, root reachable", false, Root::Absent, true, true},
        {"read-only parent, no root", false, Root::Absent, false, false},
        // /opt/helixscreen under NoNewPrivileges: install.sh replaces the contents
        // in place, and hiding the updater here would lock the user out for good.
        {"writable root in a read-only parent", false, Root::Writable, false, true},
        {"neither writable", false, Root::ReadOnly, false, false},
        {"neither writable, root reachable", false, Root::ReadOnly, true, true},
    };
    const auto read_only = fs::perms::owner_read | fs::perms::owner_exec;
    const fs::path base =
        fs::temp_directory_path() / ("helix_selfupdate_" + std::to_string(::getpid()));
    const fs::path root = base / "helixscreen";
    for (const Row& row : rows) {
        INFO(row.name);
        // Root ignores permission bits, so only the writable rows mean anything.
        if (::geteuid() == 0 && !row.parent_writable) {
            continue;
        }
        fs::create_directories(row.root == Root::Absent ? base : root);
        // Innermost first: an unwritable parent still permits chmod on its children.
        if (row.root != Root::Absent) {
            fs::permissions(root, row.root == Root::Writable ? fs::perms::owner_all : read_only);
        }
        if (!row.parent_writable) {
            fs::permissions(base, read_only);
        }

        CHECK(compute_self_update_supported(root.string(), row.can_escalate) == row.supported);

        fs::permissions(base, fs::perms::owner_all);
        if (row.root != Root::Absent) {
            fs::permissions(root, fs::perms::owner_all);
        }
        fs::remove_all(base);
    }
}
