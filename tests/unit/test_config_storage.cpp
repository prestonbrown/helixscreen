// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/mock_config_storage.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/unique_temp_dir.h"
#include "config.h"
#include "config_storage.h"
#include "core/file_io.h"
#include "panel_widget_config.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

using helix::ConfigDirGuard;

// Every symlinked layout links settings.json into a store outside the install
// root; replacing the link with a file puts the settings back where the next
// update deletes them (#2085).
TEST_CASE("file storage behind a symlink keeps the link through store and preserve_corrupt",
          "[config][storage][2085]") {
    const fs::path dir = helix::test::unique_temp_dir("helix-storage-link");
    fs::create_directories(dir / "store");
    fs::create_directories(dir / "config");
    const fs::path target = dir / "store" / "settings.json";
    const fs::path link = dir / "config" / "settings.json";
    fs::create_symlink(target, link);
    auto storage = helix::make_file_config_storage(link.string());

    REQUIRE(storage->store("{\"config_version\": 1}\n"));
    CHECK(fs::is_symlink(link));
    CHECK(helix::text_io::read_file(target.string()) == "{\"config_version\": 1}\n");

    storage->preserve_corrupt();
    CHECK(fs::is_symlink(link));
    CHECK(helix::text_io::read_file(target.string() + ".corrupt") == "{\"config_version\": 1}\n");

    REQUIRE(storage->store("{\"config_version\": 2}\n"));
    CHECK(fs::is_symlink(link));
    CHECK(helix::text_io::read_file(target.string()) == "{\"config_version\": 2}\n");

    fs::remove_all(dir);
}

// The K-Touch keeps settings.json on a 128 KB LittleFS partition of 4 KB
// blocks, and an atomic save needs room for the old and new copies at once.
// The fixture is a real 3-printer K-Touch settings.json (hosts and macro names
// redacted), written pretty-printed at 31.5 KB. With a fourth printer it must
// save under 16 KB, so a save never needs more than 8 of the 32 blocks.
TEST_CASE("small-footprint storage keeps a 4-printer K-Touch settings.json inside budget",
          "[config][storage]") {
    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = true;
    ConfigDirGuard guard("small4");
    const std::string path = (guard.dir / "settings.json").string();
    fs::copy_file("tests/fixtures/config/ktouch_3_printers.json", path);

    helix::Config cfg;
    cfg.set_storage(helix::make_file_config_storage(path, helix::ConfigFootprint::Small));
    cfg.init(path);
    REQUIRE(cfg.get_printer_ids().size() == 3);
    cfg.add_printer("printer-4", cfg.get<nlohmann::json>("/printers/printer-3", {}));

    for (const auto& id : cfg.get_printer_ids()) {
        REQUIRE(cfg.set_active_printer(id));
        helix::PanelWidgetConfig home("home", cfg);
        home.load();
        home.save();
        REQUIRE(cfg.get<nlohmann::json>(cfg.df() + "panel_widgets/home", {}).is_object());
    }
    REQUIRE(cfg.save());

    const auto bytes = fs::file_size(path);
    INFO("settings.json with 4 printers: " << bytes << " bytes");
    REQUIRE(bytes < 16 * 1024);

    // Every printer's dashboard comes back with all its widgets.
    helix::Config reread;
    reread.set_storage(helix::make_file_config_storage(path, helix::ConfigFootprint::Small));
    reread.init(path);
    for (const auto& id : cfg.get_printer_ids()) {
        REQUIRE(cfg.set_active_printer(id));
        REQUIRE(reread.set_active_printer(id));
        helix::PanelWidgetConfig before("home", cfg);
        helix::PanelWidgetConfig after("home", reread);
        before.load();
        after.load();
        CAPTURE(id);
        REQUIRE(before.entries().size() == after.entries().size());
    }

    reread.clear_path();
    cfg.clear_path();
}

namespace {
/// Boots a config stamped @p version and reports whether a .pre-migration copy
/// is left beside it.
bool boot_leaves_pre_migration_copy(helix::ConfigFootprint footprint, int version,
                                    bool stale_copy_present) {
    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = true;
    ConfigDirGuard guard("premig");
    const std::string path = (guard.dir / "settings.json").string();
    {
        std::ofstream f(path);
        f << nlohmann::json{{"config_version", version}, {"wizard_completed", true}}.dump();
    }
    if (stale_copy_present) {
        std::ofstream(path + ".pre-migration") << R"({"config_version": 3})";
    }
    helix::Config cfg;
    cfg.set_storage(helix::make_file_config_storage(path, footprint));
    cfg.init(path);
    REQUIRE(cfg.get<int>("/config_version", 0) == helix::kCurrentConfigVersion);
    const bool exists = fs::exists(path + ".pre-migration");
    cfg.clear_path();
    return exists;
}
} // namespace

TEST_CASE("small-footprint storage keeps no .pre-migration copy", "[config][storage]") {
    constexpr int migrating = helix::kCurrentConfigVersion - 1;
    REQUIRE(boot_leaves_pre_migration_copy(helix::ConfigFootprint::Standard, migrating, false));
    REQUIRE_FALSE(boot_leaves_pre_migration_copy(helix::ConfigFootprint::Small, migrating, false));
    // One an earlier build left behind goes on the next boot, migrating or not.
    REQUIRE_FALSE(boot_leaves_pre_migration_copy(helix::ConfigFootprint::Small, migrating, true));
    REQUIRE_FALSE(boot_leaves_pre_migration_copy(helix::ConfigFootprint::Small,
                                                 helix::kCurrentConfigVersion, true));
}
