// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for helix::board: the one answer to "which printer board is this process on".

#include "board_identity.h"
#include "helix_test_fixture.h"
#include "install_root_cwd.h"
#include "platform_info.h"
#include "platform_table.h"
#include "test_helpers/flashforge_layout_fixture.h"
#include "test_helpers/install_tree_fixture.h"
#include "test_helpers/scoped_board.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using helix::board::Board;
using helix::board::Evidence;
using helix::board::info;
using helix::board::resolve;
using helix::board::resolve_with_evidence;
using helix::test::make_flashforge_layout;

TEST_CASE("no board defaults to external updates without its firmware's package running",
          "[board][update]") {
    // The test binary is nobody's firmware package, so even the U1 row self-updates.
    helix::set_external_updates_default_override(-1);
    for (int i = 0; i < helix::board::kBoardCount; ++i) {
        const auto b = static_cast<Board>(i);
        helix::test::ScopedBoard scoped(b);
        INFO("board: " << info(b).key);
        CHECK_FALSE(helix::platform_defaults_to_external_updates());
    }
}

namespace {

struct TempDirGuard {
    fs::path path;
    TempDirGuard() {
        path = helix::test::unique_temp_dir("helix-board-test");
        fs::create_directories(path);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

namespace {

/// A host root carrying /usr/bin/update-cosmos with @p mode, the OpenCentauri COSMOS tool.
std::string make_cosmos_root(const fs::path& root, fs::perms mode) {
    fs::create_directories(root / "usr/bin");
    const fs::path tool = root / "usr/bin/update-cosmos";
    std::ofstream(tool) << "#!/bin/sh\n";
    fs::permissions(tool, mode);
    return root.string();
}

} // namespace

TEST_CASE("board::resolve names an armv7 board only from its own firmware's evidence", "[board]") {
    TempDirGuard tmp;
    const auto exec = fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read;
    CHECK(resolve("armv7", make_cosmos_root(tmp.path / "cosmos", exec)) == Board::Cc1);
    // Either other Centauri Carbon marker alone, with no update tool at all.
    const fs::path conf = tmp.path / "cosmos-conf";
    fs::create_directories(conf / "etc/klipper/config");
    std::ofstream(conf / "etc/klipper/config/cosmos.conf") << "[ui]\n";
    CHECK(resolve("armv7", conf.string()) == Board::Cc1);
    const fs::path partition = tmp.path / "user-resource";
    fs::create_directories(partition / "user-resource");
    CHECK(resolve("armv7", partition.string()) == Board::Cc1);
    // The partition is the weakest marker: beside an AD5M firmware's tree it loses.
    for (const char* layout : {"zmod-marker", "zmod-prog"}) {
        INFO("layout: " << layout);
        const fs::path both = make_flashforge_layout(tmp.path / "both", layout);
        fs::create_directories(both / "user-resource");
        CHECK(resolve("armv7", both.string()) == Board::Ad5m);
    }

    // Every AD5M firmware: stock FlashForge, ZMOD, both Forge-X descriptors and its overlay
    // root, and Klipper Mod before and after v00.06.
    for (const char* layout : {"zmod-prog", "zmod-marker", "forgex-common", "forgex-common-host"}) {
        INFO("layout: " << layout);
        CHECK(resolve("armv7", make_flashforge_layout(tmp.path / "ff", layout).string()) ==
              Board::Ad5m);
    }
    for (const char* dir :
         {"opt/config/mod/.root", "root/printer_software", "mnt/data/.klipper_mod"}) {
        INFO("dir: " << dir);
        const fs::path host = tmp.path / "mods" / fs::path(dir).filename().string();
        fs::create_directories(host / dir);
        CHECK(resolve("armv7", host.string()) == Board::Ad5m);
    }

    // Neither board's evidence, or a COSMOS tool that cannot run: Generic, so neither
    // board's PWM, panel or update package is applied to the other.
    CHECK(resolve("armv7", (tmp.path / "empty").string()) == Board::Generic);
    CHECK(resolve("armv7", make_cosmos_root(tmp.path / "noexec", fs::perms::owner_read)) ==
          Board::Generic);
}

/// A host whose device tree lists @p compatible, NUL-separated as the kernel writes it.
void write_dt_compatible(const fs::path& root, const std::vector<std::string>& compatible) {
    fs::create_directories(root / "proc/device-tree");
    std::ofstream out(root / "proc/device-tree/compatible", std::ios::binary);
    for (const auto& entry : compatible)
        out.write(entry.c_str(), static_cast<std::streamsize>(entry.size() + 1));
}

TEST_CASE("board::resolve_with_evidence names the board and the signal that decided it",
          "[board]") {
    TempDirGuard tmp;
    const auto exec = fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read;
    const std::string bare = (tmp.path / "bare").string();
    fs::create_directories(bare);
    const std::string cosmos = make_cosmos_root(tmp.path / "cosmos", exec);
    fs::create_directories(tmp.path / "user-resource/user-resource");
    const std::string partition = (tmp.path / "user-resource").string();
    const auto ff = [&tmp](const char* dir, const char* layout, const char* machine = "") {
        return make_flashforge_layout(tmp.path / dir, layout, machine).string();
    };

    struct Row {
        const char* name;
        const char* key;
        std::string root;
        const char* package;
        Board board;
        Evidence evidence;
    };
    const Row rows[] = {
        {"platform key", "ad5m", bare, "", Board::Ad5m, Evidence::PlatformKey},
        {"AD5X id", "mips", ff("a", "zmod-prog", "AD5X"), "", Board::Ad5x,
         Evidence::FlashForgeMachineId},
        {"Creator5 id", "mips", ff("b", "zmod-prog", "Creator5"), "", Board::Creator5,
         Evidence::FlashForgeMachineId},
        {"Creator5Pro id", "mips", ff("c", "zmod-prog", "Creator5Pro"), "", Board::Creator5Pro,
         Evidence::FlashForgeMachineId},
        {"mod tree, no id", "mips", ff("fx", "forgex"), "", Board::Ad5x,
         Evidence::FlashForgeModTree},
        {"no FlashForge tree", "mips", ff("k1", "plain"), "", Board::K1,
         Evidence::NoFlashForgeTree},
        {"COSMOS tool", "armv7", cosmos, "", Board::Cc1, Evidence::CosmosHost},
        {"COSMOS outranks the package", "armv7", cosmos, "helixscreen-ad5m.zip", Board::Cc1,
         Evidence::CosmosHost},
        {"AD5M tree", "armv7", ff("ff", "zmod-prog"), "", Board::Ad5m, Evidence::Ad5mFirmware},
        {"AD5M tree outranks the package", "armv7", ff("ff2", "zmod-marker"), "helixscreen-cc1.zip",
         Board::Ad5m, Evidence::Ad5mFirmware},
        {"CC1 partition", "armv7", partition, "", Board::Cc1, Evidence::UserResourcePartition},
        {"ad5m package", "armv7", bare, "helixscreen-ad5m.zip", Board::Ad5m, Evidence::Package},
        {"cc1 package", "armv7", bare, "helixscreen-cc1.zip", Board::Cc1, Evidence::Package},
        {"no package", "armv7", bare, "", Board::Generic, Evidence::None},
        {"another build's package", "armv7", bare, "helixscreen-k1.zip", Board::Generic,
         Evidence::None},
        {"generic armv7 package", "armv7", bare, "helixscreen-armv7.zip", Board::Generic,
         Evidence::None},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = resolve_with_evidence(row.key, row.root, row.package);
        CHECK(r.board == row.board);
        CHECK(r.evidence == row.evidence);
    }
    CHECK(std::string(helix::board::evidence_name(Evidence::CosmosHost)) == "update-cosmos");
}

TEST_CASE("the FLSUN V400 is the Centauri's partition on the V400's SoC", "[board]") {
    TempDirGuard tmp;
    const std::vector<std::string> r818{"allwinner,r818", "arm,sun50iw10p1"};
    const fs::path v400 = tmp.path / "v400";
    fs::create_directories(v400 / "user-resource");
    write_dt_compatible(v400, r818);
    // It runs the Centauri Carbon's package, which must not name it a Centauri.
    const auto r = resolve_with_evidence("armv7", v400.string(), "helixscreen-cc1.zip");
    CHECK(r.board == Board::FlsunV400);
    CHECK(r.evidence == Evidence::UserResourceAndSoc);

    const fs::path centauri = tmp.path / "centauri";
    fs::create_directories(centauri / "user-resource");
    write_dt_compatible(centauri, {"allwinner,r528", "arm,sun8iw20p1"});
    CHECK(resolve("armv7", centauri.string()) == Board::Cc1);
    // COSMOS's own files name the Centauri whatever the SoC.
    const fs::path cosmos = tmp.path / "cosmos";
    fs::create_directories(cosmos / "user-resource");
    fs::create_directories(cosmos / "etc/klipper/config");
    std::ofstream(cosmos / "etc/klipper/config/cosmos.conf") << "[ui]\n";
    write_dt_compatible(cosmos, r818);
    CHECK(resolve("armv7", cosmos.string()) == Board::Cc1);
    // Creality's Sonic Pad has the same SoC and no such partition.
    const fs::path sonic = tmp.path / "sonic";
    write_dt_compatible(sonic, r818);
    CHECK(resolve("armv7", sonic.string()) == Board::Generic);
}

TEST_CASE("installed_package_asset reads the install's release_info.json asset_name", "[board]") {
    TempDirGuard tmp;
    const fs::path good = tmp.path / "good";
    fs::create_directories(good);
    std::ofstream(good / "release_info.json")
        << R"({"project_name":"helixscreen","asset_name":"helixscreen-cc1.zip"})";
    CHECK(helix::board::installed_package_asset(good.string()) == "helixscreen-cc1.zip");

    const fs::path junk = tmp.path / "junk";
    fs::create_directories(junk);
    std::ofstream(junk / "release_info.json") << "{not json";
    CHECK(helix::board::installed_package_asset(junk.string()).empty());
    CHECK(helix::board::installed_package_asset((tmp.path / "none").string()).empty());
    CHECK(helix::board::installed_package_asset("").empty());
}

TEST_CASE("board::resolve never probes for a compile-time board", "[board]") {
    TempDirGuard tmp;
    const std::string c5 =
        make_flashforge_layout(tmp.path / "c5", "zmod-prog", "Creator5").string();
    const std::string ad5x = make_flashforge_layout(tmp.path / "x", "zmod-prog", "AD5X").string();
    const std::string plain = make_flashforge_layout(tmp.path, "plain").string();

    CHECK(resolve("k2", c5) == Board::K2);
    CHECK(resolve("pi", ad5x) == Board::Generic);
    CHECK(resolve("ad5m", plain) == Board::Ad5m);
    CHECK(resolve("esp32", ad5x) == Board::Generic);
    CHECK(resolve("k1", ad5x) == Board::K1);
    CHECK(resolve("cc1", ad5x) == Board::Cc1);
    CHECK(resolve("snapmaker-u1", ad5x) == Board::SnapmakerU1);
    CHECK(resolve("ad5x", plain) == Board::Ad5x);
}

TEST_CASE("each board row's hardware facts and release names", "[board]") {
    // camera: a FlashForge kernel crashes when a camera streamer is woken on v4l2_open.
    // sysfs: only the AD5M's PWM controller carries a buzzer, the CC1's drives the backlight.
    // dhcp: only the AD5M leaves DHCP on a Wi-Fi join it did not make to nobody.
    struct Row {
        Board board;
        bool camera, dims_after_boot, jz_piezo, reduced, sysfs_buzzer, dhcp;
        const char* legacy_asset; // "" for none
    };
    const Row rows[] = {
        {Board::Generic, true, false, false, false, false, false, ""},
        {Board::Ad5m, false, true, false, false, true, true, "ad5m"},
        {Board::Ad5x, false, true, true, false, false, false, "ad5x"},
        {Board::Creator5, false, true, true, false, false, false, ""},
        {Board::Creator5Pro, false, true, true, false, false, false, ""},
        {Board::K1, true, false, false, false, false, false, "k1"},
        {Board::K2, true, false, false, true, false, false, ""},
        {Board::Cc1, true, false, false, false, false, false, "cc1"},
        {Board::FlsunV400, true, false, false, false, false, false, "cc1"},
        {Board::SnapmakerU1, true, false, false, false, false, false, ""},
    };
    for (const Row& row : rows) {
        INFO("board: " << info(row.board).key);
        const auto& b = info(row.board);
        CHECK(b.local_camera_probe_safe == row.camera);
        CHECK(b.firmware_dims_backlight_after_boot == row.dims_after_boot);
        CHECK(b.has_jz_pwm_piezo == row.jz_piezo);
        CHECK(b.reduced_effects == row.reduced);
        CHECK(b.sysfs_pwm_buzzer == row.sysfs_buzzer);
        CHECK(b.app_starts_wifi_dhcp == row.dhcp);
        CHECK(std::string(b.legacy_release_asset ? b.legacy_release_asset : "") ==
              row.legacy_asset);
        CHECK((b.firmware_package_dir != nullptr) == (row.board == Board::SnapmakerU1));
    }
    CHECK(std::string(info(Board::SnapmakerU1).firmware_package_dir) == "/oem/apps/helixscreen");
    CHECK(std::string(info(Board::SnapmakerU1).installer_root) == "/userdata/helixscreen");
}

namespace {

fs::path touch_exe(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "elf";
    return p;
}

/// PAXX's extended-pkg layout: a versioned dir with `latest` pointing at it.
fs::path make_paxx_package(const fs::path& root) {
    const fs::path apps = root / "oem/apps/helixscreen";
    const fs::path binary = touch_exe(apps / "helixscreen-1.0.5/bin/helix-screen");
    fs::create_directory_symlink("helixscreen-1.0.5", apps / "latest");
    return binary;
}

} // namespace

TEST_CASE("only PAXX's package, or an unprovable executable beside it, is firmware-managed",
          "[board][update]") {
    using helix::board::firmware_manages_updates;
    TempDirGuard tmp;
    const std::string root = tmp.path.string();
    const fs::path ours = touch_exe(tmp.path / "userdata/helixscreen/bin/helix-screen");
    const fs::path elsewhere = touch_exe(tmp.path / "opt/helix/bin/helix-screen");
    const fs::path missing = tmp.path / "missing";

    // With no PAXX package, nothing is its install.
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, ours.string(), root));
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, missing.string(), root));

    // With /oem/apps/helixscreen present, anything not provably ours is left to the firmware.
    fs::create_directories(tmp.path / "oem/apps/helixscreen");
    CHECK(firmware_manages_updates(Board::SnapmakerU1, missing.string(), root));
    CHECK(firmware_manages_updates(Board::SnapmakerU1, elsewhere.string(), root));
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, ours.string(), root));

    // The package, and an older version dir left beside the one `latest` names.
    const fs::path package = make_paxx_package(tmp.path);
    const fs::path older =
        touch_exe(tmp.path / "oem/apps/helixscreen/helixscreen-1.0.4/bin/helix-screen");
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, ours.string(), root));
    // Launched through the lmd hook's bind mount over /usr/bin/gui: same file, other path.
    // A hard link gives the test that same device-and-inode identity.
    fs::create_directories(tmp.path / "usr/bin");
    fs::create_hard_link(package, tmp.path / "usr/bin/gui");
    fs::create_hard_link(older, tmp.path / "usr/bin/gui-old");

    for (const fs::path& exe : {package, tmp.path / "oem/apps/helixscreen/latest/bin/helix-screen",
                                older, tmp.path / "usr/bin/gui", tmp.path / "usr/bin/gui-old"}) {
        INFO(exe.string());
        CHECK(firmware_manages_updates(Board::SnapmakerU1, exe.string(), root));
    }
    CHECK(firmware_manages_updates(Board::SnapmakerU1, (tmp.path / "usr/bin/gui").string(),
                                   root + "/"));
    // Only the U1 row names a package; the same layout means nothing to another board.
    CHECK_FALSE(firmware_manages_updates(Board::K1, package.string(), root));
    CHECK_FALSE(firmware_manages_updates(Board::Generic, package.string(), root));
}

TEST_CASE("firmware_package_root names the PAXX package through latest when latest runs",
          "[board][install_root]") {
    using helix::board::firmware_package_root;
    helix::test::InstallTreeFixture tree;
    const fs::path gui = tree.make_paxx_bind_mount("1.1.0");
    const std::string apps = tree.root + "/oem/apps/helixscreen";

    // latest is the path PAXX keeps pointing at what it runs, so a plugin linked
    // through it survives the upgrade that deletes the version dir.
    CHECK(firmware_package_root(Board::SnapmakerU1, gui.string(), tree.root) == apps + "/latest");
    CHECK(firmware_package_root(Board::SnapmakerU1, apps + "/1.1.0/bin/helix-screen", tree.root) ==
          apps + "/latest");

    // A version dir latest does not name is only reachable by its own path.
    const fs::path older = tree.make_tree("oem/apps/helixscreen/1.0.9");
    CHECK(firmware_package_root(Board::SnapmakerU1, older.string(), tree.root) == apps + "/1.0.9");

    // Our own install beside it is not the package, and no other board has one.
    const fs::path ours = tree.make_tree("userdata/helixscreen");
    CHECK_FALSE(firmware_package_root(Board::SnapmakerU1, ours.string(), tree.root));
    CHECK_FALSE(firmware_package_root(Board::SnapmakerU1, tree.root + "/missing", tree.root));
    CHECK_FALSE(firmware_package_root(Board::K1, gui.string(), tree.root));
}

TEST_CASE("chdir_to_install_root leaves a deleted working directory for the install root",
          "[board][install_root]") {
    helix::test::InstallTreeFixture tree;
    const fs::path exe = tree.make_tree("opt/helixscreen");
    const fs::path install = exe.parent_path().parent_path();

    // The cwd a watchdog is left with after an update deletes the tree it started in.
    const fs::path stale = tree.make_tree("opt/helixscreen.old").parent_path().parent_path();
    const fs::path original = fs::current_path();
    REQUIRE(chdir(stale.c_str()) == 0);
    fs::remove_all(stale);

    const std::string entered = helix::board::chdir_to_install_root(exe.string());
    char buf[4096];
    const char* cwd = getcwd(buf, sizeof(buf));
    const std::string now = cwd ? cwd : "";
    REQUIRE(chdir(original.c_str()) == 0);

    CHECK(entered == install.string());
    CHECK(fs::equivalent(now, install));
}

TEST_CASE("chdir_to_install_root changes nothing when no install tree is found",
          "[board][install_root]") {
    const fs::path before = fs::current_path();
    CHECK(helix::board::chdir_to_install_root("/nonexistent/bin/helix-screen").empty());
    CHECK(fs::current_path() == before);
}
