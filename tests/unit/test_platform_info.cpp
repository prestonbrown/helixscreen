// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for helix::flashforge_mod_tree — the FlashForge mod-tree
// recognition probe (ZMOD markers or a reachable Forge-X mod tree) that
// gates the log collector's mod_data paths and, with the machine id, tells the
// boards sharing the unified MIPS build apart. Pinned to the SAME truth table as the launcher's
// heap-diag gate (tests/shell/test_helix_launcher_env.bats, "heap diag:"
// cases): a Forge-X chroot carries none of the ZMOD markers, so the reachable
// mod git tree (.shell/platform.sh) is the recognition evidence there.

#include "platform_info.h"
#include "test_helpers/flashforge_layout_fixture.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

namespace {

struct TempDirGuard {
    fs::path path;
    TempDirGuard() {
        path = helix::test::unique_temp_dir("helix-layout-test");
        fs::create_directories(path);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

namespace {

/// Writes @p text to @p rel under @p root, creating parent directories.
void write_probe_file(const fs::path& root, const fs::path& rel, const std::string& text) {
    fs::create_directories(root / rel.parent_path());
    std::ofstream out(root / rel, std::ios::binary);
    out << text;
}

} // namespace

TEST_CASE("helix::flashforge_machine_id falls back to the os-release codename",
          "[platform_info][machine-id]") {
    TempDirGuard tmp;
    // The Z-Mod chroot's start.sh writes VERSION_CODENAME="<MACHINE> <version>"
    // on every boot; the first word is the board, the rest is firmware version.
    write_probe_file(tmp.path, "etc/os-release",
                     "ID=buildroot\nVERSION_CODENAME=\"Creator5Pro 1.9.9\"\n");
    REQUIRE(helix::flashforge_machine_id(tmp.path.string()) ==
            helix::FlashForgeMachine::Creator5Pro);

    // A distro codename left over (bookworm & co) fails the whole-value match.
    write_probe_file(tmp.path, "etc/os-release", "VERSION_CODENAME=\"bookworm\"\n");
    REQUIRE_FALSE(helix::flashforge_machine_id(tmp.path.string()).has_value());
}
