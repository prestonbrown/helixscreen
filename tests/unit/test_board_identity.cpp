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

TEST_CASE("only FlashForge firmware re-asserts brightness after boot", "[board]") {
    for (Board b : {Board::Ad5m, Board::Ad5x, Board::Creator5, Board::Creator5Pro})
        CHECK(info(b).firmware_dims_backlight_after_boot);
    for (Board b : {Board::Cc1, Board::K1, Board::K2, Board::SnapmakerU1, Board::Generic})
        CHECK_FALSE(info(b).firmware_dims_backlight_after_boot);
}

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

TEST_CASE("the AD5M has no jz_pwm piezo", "[board]") {
    CHECK_FALSE(info(Board::Ad5m).has_jz_pwm_piezo);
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

TEST_CASE("board::resolve names every FlashForge MIPS board from its machine id", "[board]") {
    TempDirGuard tmp;
    CHECK(resolve("mips", make_flashforge_layout(tmp.path / "a", "zmod-prog", "AD5X").string()) ==
          Board::Ad5x);
    CHECK(
        resolve("mips", make_flashforge_layout(tmp.path / "b", "zmod-prog", "Creator5").string()) ==
        Board::Creator5);
    CHECK(resolve("mips",
                  make_flashforge_layout(tmp.path / "c", "zmod-prog", "Creator5Pro").string()) ==
          Board::Creator5Pro);
}

TEST_CASE("board::resolve calls a mod tree with no machine id an AD5X and nothing at all a K1",
          "[board]") {
    TempDirGuard tmp;
    CHECK(resolve("mips", make_flashforge_layout(tmp.path, "forgex").string()) == Board::Ad5x);
    CHECK(resolve("mips", make_flashforge_layout(tmp.path, "plain").string()) == Board::K1);
}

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

TEST_CASE("an armv7 host with no board markers takes the board its package is for", "[board]") {
    TempDirGuard tmp;
    const std::string bare = (tmp.path / "bare").string();
    fs::create_directories(bare);
    CHECK(resolve("armv7", bare, "helixscreen-ad5m.zip") == Board::Ad5m);
    CHECK(resolve("armv7", bare, "helixscreen-cc1.zip") == Board::Cc1);
    // No package, or a package that is none of this build's boards.
    CHECK(resolve("armv7", bare, "") == Board::Generic);
    CHECK(resolve("armv7", bare, "helixscreen-k1.zip") == Board::Generic);
    CHECK(resolve("armv7", bare, "helixscreen-armv7.zip") == Board::Generic);
}

TEST_CASE("a board's own markers outrank the package it was installed from", "[board]") {
    TempDirGuard tmp;
    const auto exec = fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read;
    CHECK(resolve("armv7", make_cosmos_root(tmp.path / "cosmos", exec), "helixscreen-ad5m.zip") ==
          Board::Cc1);
    CHECK(resolve("armv7", make_flashforge_layout(tmp.path / "ff", "zmod-marker").string(),
                  "helixscreen-cc1.zip") == Board::Ad5m);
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

TEST_CASE("every Board has a row and its key round-trips", "[board]") {
    const std::set<std::string> expected = {"generic",      "ad5m",        "ad5x", "creator5",
                                            "creator5-pro", "k1",          "k2",   "cc1",
                                            "flsun-v400",   "snapmaker-u1"};
    std::set<std::string> seen;
    for (int i = 0; i < helix::board::kBoardCount; ++i) {
        const auto b = static_cast<Board>(i);
        INFO("board index " << i);
        CHECK(info(b).board == b);
        seen.insert(info(b).key);
    }
    CHECK(seen == expected);
}

TEST_CASE("board rows carry the spec's values", "[board]") {
    // Camera probe: false on every FlashForge board, whose kernel crashes when a camera
    // streamer is woken on v4l2_open.
    for (Board b : {Board::Ad5m, Board::Ad5x, Board::Creator5, Board::Creator5Pro})
        CHECK_FALSE(info(b).local_camera_probe_safe);
    for (Board b :
         {Board::Generic, Board::K1, Board::K2, Board::Cc1, Board::FlsunV400, Board::SnapmakerU1})
        CHECK(info(b).local_camera_probe_safe);

    // The jz_pwm piezo is on the AD5X family only.
    for (Board b : {Board::Ad5x, Board::Creator5, Board::Creator5Pro})
        CHECK(info(b).has_jz_pwm_piezo);
    for (Board b : {Board::Generic, Board::Ad5m, Board::K1, Board::K2, Board::Cc1, Board::FlsunV400,
                    Board::SnapmakerU1})
        CHECK_FALSE(info(b).has_jz_pwm_piezo);

    CHECK(info(Board::K2).reduced_effects);
    for (Board b : {Board::Generic, Board::Ad5m, Board::Ad5x, Board::Creator5, Board::Creator5Pro,
                    Board::K1, Board::Cc1, Board::FlsunV400, Board::SnapmakerU1})
        CHECK_FALSE(info(b).reduced_effects);

    for (Board b : {Board::Ad5m, Board::Ad5x, Board::Creator5, Board::Creator5Pro})
        CHECK(info(b).firmware_dims_backlight_after_boot);
    for (Board b :
         {Board::Generic, Board::K1, Board::K2, Board::Cc1, Board::FlsunV400, Board::SnapmakerU1})
        CHECK_FALSE(info(b).firmware_dims_backlight_after_boot);

    CHECK(std::string(info(Board::SnapmakerU1).firmware_package_dir) == "/oem/apps/helixscreen");
    CHECK(std::string(info(Board::SnapmakerU1).installer_root) == "/userdata/helixscreen");
    for (Board b : {Board::Generic, Board::Ad5m, Board::Ad5x, Board::Creator5, Board::Creator5Pro,
                    Board::K1, Board::K2, Board::Cc1, Board::FlsunV400})
        CHECK(info(b).firmware_package_dir == nullptr);

    CHECK(std::string(info(Board::Ad5x).legacy_release_asset) == "ad5x");
    CHECK(std::string(info(Board::K1).legacy_release_asset) == "k1");
    CHECK(std::string(info(Board::Ad5m).legacy_release_asset) == "ad5m");
    CHECK(std::string(info(Board::Cc1).legacy_release_asset) == "cc1");
    CHECK(std::string(info(Board::FlsunV400).legacy_release_asset) == "cc1");
    for (Board b :
         {Board::Generic, Board::Creator5, Board::Creator5Pro, Board::K2, Board::SnapmakerU1})
        CHECK(info(b).legacy_release_asset == nullptr);

    // Only the AD5M's sysfs PWM controller carries a buzzer; the Centauri Carbon's drives
    // its backlight.
    CHECK(info(Board::Ad5m).sysfs_pwm_buzzer);
    for (Board b : {Board::Generic, Board::Ad5x, Board::Creator5, Board::Creator5Pro, Board::K1,
                    Board::K2, Board::Cc1, Board::FlsunV400, Board::SnapmakerU1})
        CHECK_FALSE(info(b).sysfs_pwm_buzzer);

    // Only the AD5M's firmware leaves DHCP on a Wi-Fi join it did not make to nobody.
    CHECK(info(Board::Ad5m).app_starts_wifi_dhcp);
    for (Board b : {Board::Generic, Board::Ad5x, Board::Creator5, Board::Creator5Pro, Board::K1,
                    Board::K2, Board::Cc1, Board::FlsunV400, Board::SnapmakerU1})
        CHECK_FALSE(info(b).app_starts_wifi_dhcp);

    CHECK(std::string(info(Board::Generic).display_name).empty());
    CHECK(std::string(info(Board::Creator5Pro).display_name) == "FlashForge Creator 5 Pro");
    CHECK(std::string(info(Board::Cc1).display_name) == "Elegoo Centauri Carbon");
}

TEST_CASE("the override wins and a fixture resets it", "[board]") {
    const Board real = resolve(helix::platform::current_key());
    {
        HelixTestFixture fixture;
        helix::board::set_current_override(Board::Creator5Pro);
        CHECK(helix::board::current() == Board::Creator5Pro);
        CHECK(std::string(helix::board::current_info().key) == "creator5-pro");
    }
    // The fixture's destructor ran reset_all(): the next test sees the build's real board.
    CHECK(helix::board::current() == real);

    helix::board::set_current_override(Board::K2);
    HelixTestFixture next;
    CHECK(helix::board::current() == real);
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

TEST_CASE("a stock-firmware U1 install manages its own updates", "[board][update]") {
    using helix::board::firmware_manages_updates;
    TempDirGuard tmp;
    const fs::path ours = touch_exe(tmp.path / "userdata/helixscreen/bin/helix-screen");

    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, ours.string(), tmp.path.string()));

    // A PAXX package on the same box does not own an install of ours that runs beside it.
    make_paxx_package(tmp.path);
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, ours.string(), tmp.path.string()));
}

TEST_CASE("PAXX's own HelixScreen package is firmware-managed", "[board][update]") {
    using helix::board::firmware_manages_updates;
    TempDirGuard tmp;
    const fs::path package = make_paxx_package(tmp.path);

    // Launched by its path, as `extended-pkg helixscreen exec` does.
    CHECK(firmware_manages_updates(Board::SnapmakerU1, package.string(), tmp.path.string()));
    CHECK(firmware_manages_updates(
        Board::SnapmakerU1, (tmp.path / "oem/apps/helixscreen/latest/bin/helix-screen").string(),
        tmp.path.string()));

    // Launched through the lmd hook's bind mount over /usr/bin/gui: same file, other path.
    // A hard link gives the test that same device-and-inode identity.
    const fs::path gui = tmp.path / "usr/bin/gui";
    fs::create_directories(gui.parent_path());
    fs::create_hard_link(package, gui);
    CHECK(firmware_manages_updates(Board::SnapmakerU1, gui.string(), tmp.path.string()));
    CHECK(firmware_manages_updates(Board::SnapmakerU1, gui.string(), tmp.path.string() + "/"));

    // Only the U1 row names a package; the same layout means nothing to another board.
    CHECK_FALSE(firmware_manages_updates(Board::K1, package.string(), tmp.path.string()));
    CHECK_FALSE(firmware_manages_updates(Board::Generic, package.string(), tmp.path.string()));
}

TEST_CASE("a PAXX version dir that latest does not name is still firmware-managed",
          "[board][update]") {
    using helix::board::firmware_manages_updates;
    TempDirGuard tmp;
    make_paxx_package(tmp.path);
    // An older version dir left beside the one `latest` names, launched by its own path.
    const fs::path older =
        touch_exe(tmp.path / "oem/apps/helixscreen/helixscreen-1.0.4/bin/helix-screen");
    CHECK(firmware_manages_updates(Board::SnapmakerU1, older.string(), tmp.path.string()));

    // The same file reached through another path, as the lmd hook's bind mount does.
    const fs::path gui = tmp.path / "usr/bin/gui";
    fs::create_directories(gui.parent_path());
    fs::create_hard_link(older, gui);
    CHECK(firmware_manages_updates(Board::SnapmakerU1, gui.string(), tmp.path.string()));
}

TEST_CASE("an unidentifiable executable beside a PAXX package is firmware-managed",
          "[board][update]") {
    using helix::board::firmware_manages_updates;
    TempDirGuard tmp;

    // No PAXX package: a stat failure cannot be PAXX's install, so it self-updates.
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, (tmp.path / "missing").string(),
                                         tmp.path.string()));

    // With /oem/apps/helixscreen present, anything not provably ours is left to the firmware.
    fs::create_directories(tmp.path / "oem/apps/helixscreen");
    CHECK(firmware_manages_updates(Board::SnapmakerU1, (tmp.path / "missing").string(),
                                   tmp.path.string()));
    const fs::path elsewhere = touch_exe(tmp.path / "opt/helix/bin/helix-screen");
    CHECK(firmware_manages_updates(Board::SnapmakerU1, elsewhere.string(), tmp.path.string()));

    // Our own install root stays ours even then.
    const fs::path ours = touch_exe(tmp.path / "userdata/helixscreen/bin/helix-screen");
    CHECK_FALSE(firmware_manages_updates(Board::SnapmakerU1, ours.string(), tmp.path.string()));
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

TEST_CASE("board::resolve_with_evidence names the signal that decided the board", "[board]") {
    TempDirGuard tmp;
    const auto exec = fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read;
    const auto at = [](const std::string& key, const std::string& root,
                       const std::string& package = "") {
        return resolve_with_evidence(key, root, package).evidence;
    };

    CHECK(at("ad5m", tmp.path.string()) == Evidence::PlatformKey);
    CHECK(at("armv7", make_cosmos_root(tmp.path / "cosmos", exec)) == Evidence::CosmosHost);
    CHECK(at("armv7", make_flashforge_layout(tmp.path / "ff", "zmod-prog").string()) ==
          Evidence::Ad5mFirmware);
    const fs::path partition = tmp.path / "user-resource";
    fs::create_directories(partition / "user-resource");
    CHECK(at("armv7", partition.string()) == Evidence::UserResourcePartition);
    const std::string bare = (tmp.path / "bare").string();
    CHECK(at("armv7", bare, "helixscreen-ad5m.zip") == Evidence::Package);
    CHECK(at("armv7", bare) == Evidence::None);
    CHECK(at("mips", make_flashforge_layout(tmp.path / "x", "zmod-prog", "AD5X").string()) ==
          Evidence::FlashForgeMachineId);
    CHECK(at("mips", make_flashforge_layout(tmp.path / "fx", "forgex").string()) ==
          Evidence::FlashForgeModTree);
    CHECK(at("mips", make_flashforge_layout(tmp.path / "k1", "plain").string()) ==
          Evidence::NoFlashForgeTree);

    // The decision and its evidence travel together.
    const auto r = resolve_with_evidence("armv7", bare, "helixscreen-cc1.zip");
    CHECK(r.board == helix::board::Board::Cc1);
    CHECK(r.evidence == Evidence::Package);
    CHECK(std::string(helix::board::evidence_name(Evidence::CosmosHost)) == "update-cosmos");
}
