// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/mock_config_storage.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/unique_temp_dir.h"
#include "app_constants.h"
#include "config.h"
#include "config_storage.h"
#include "core/file_io.h"
#include "helix_test_fixture.h"
#include "json_utils.h"
#include "moonraker_config_manager.h"
#include "panel_widget_config.h"
#include "test_helpers/config_dir_guard.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

// Resolving a filename Moonraker reported to a path the file API takes
//
// server.config names each loaded file relative to the root config's directory,
// or by absolute path outside it; the file API addresses files under its
// "config" root. K1 and U1 report names under that root, K2 a vendor file the
// API does not serve, AD5M another tree whose tail is served. So the result is
// a list of candidates, and a speculative one needs an exact content match
// before anything is written.

using helix::MoonrakerConfigManager;

TEST_CASE("candidate_config_paths ranks the paths a reported filename may be served under",
          "[config_candidates][speculative]") {
    const char* const k2_root = "/mnt/UDISK/printer_data/config";
    struct Row {
        const char* reported;
        const char* root; // "": none reported
        std::vector<std::string> expected;
        bool speculative;
    };
    const Row rows[] = {
        {"moonraker.conf", "/usr/data/printer_data/config", {"moonraker.conf"}, false},
        {"extended/moonraker/04_remote_screen.cfg",
         "/oem/printer_data/config",
         {"extended/moonraker/04_remote_screen.cfg"},
         false},
        {"sub/helixscreen.conf", "", {"sub/helixscreen.conf"}, false},
        // Under the root: the prefix is stripped, a trailing slash or not.
        {"/usr/data/printer_data/config/sub/dir/x.conf",
         "/usr/data/printer_data/config",
         {"sub/dir/x.conf"},
         false},
        {"/opt/config/helixscreen.conf", "/opt/config/", {"helixscreen.conf"}, false},
        // Outside the root: the tail after the last "config", then the basename, once each.
        {"/root/printer_data/config/moonraker.conf", "/opt/config", {"moonraker.conf"}, true},
        {"/root/printer_data/config/mod_data/user.moonraker.conf",
         "/opt/config",
         {"mod_data/user.moonraker.conf", "user.moonraker.conf"},
         true},
        {"/config/printer_data/config/mod_data/x.conf",
         "/opt/config",
         {"mod_data/x.conf", "x.conf"},
         true},
        {"/usr/share/moonraker/moonraker.conf", k2_root, {"moonraker.conf"}, true},
        {"/root/printer_data/config/moonraker.conf", "", {"moonraker.conf"}, true},
        // A lookalike sibling of the root is outside it.
        {"/mnt/UDISK/printer_data/config_backup/helixscreen.conf",
         k2_root,
         {"helixscreen.conf"},
         true},
        // A traversal never becomes a write target.
        {"../outside.conf", k2_root, {}, false},
        {"/mnt/UDISK/printer_data/config/../evil.conf", k2_root, {}, false},
        {"/root/printer_data/config/../evil.conf", "/opt/config", {}, false},
        {"/root/printer_data/config/mod_data/../../evil.conf", "/opt/config", {}, false},
        // Nothing that names a file.
        {"", "/opt/config", {}, false},
        {"   ", "/opt/config", {}, false},
        {"/", "/opt/config", {}, true},
        {"/opt/config", "/opt/config", {}, false},
        {"/opt/config/", "/opt/config", {}, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.reported, row.root);
        CHECK(MoonrakerConfigManager::candidate_config_paths(row.reported, row.root) ==
              row.expected);
        CHECK(MoonrakerConfigManager::candidates_are_speculative(row.reported, row.root) ==
              row.speculative);
    }
}

// A binary that only reads the config (the watchdog's crash dialog) loads
// with LoadPolicy::kReadOnly. It runs no versioned migration and saves
// nothing, so the file stays as it is until the app migrates it, whatever
// such a binary does afterwards.

namespace {

using helix::Config;
namespace fs = std::filesystem;

std::string text_of(const std::string& path) {
    std::ifstream ifs(path);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

/// settings.json from an older build: the calibration still where the
/// structural moves find it, and Flying Toasters as the screensaver.
nlohmann::json document_at(int config_version) {
    return {
        {"config_version", config_version},
        {"wizard_completed", true},
        {"printers", {{"default", {{"moonraker_host", "127.0.0.1"}}}}},
        {"display",
         {{"screensaver_type", 1}, {"calibration", {{"valid", true}, {"recheck_pending", false}}}}},
    };
}

/// The settings.json a release tarball ships: no version, wizard not run.
nlohmann::json packaged_document() {
    return {
        {"wizard_completed", false},
        {"printers", {{"default", {{"moonraker_host", "127.0.0.1"}}}}},
    };
}

/// What the display backend does when it invalidates a stale calibration.
/// Returns what its save() returned.
bool invalidate_calibration(Config& config) {
    config.set<bool>("/input/calibration/valid", false);
    config.set<bool>("/input/calibration/recheck_pending", false);
    return config.save();
}

/// A Config of its own on a sandboxed settings.json. The base fixture empties
/// the rolling-backup tiers the process shares, so what a case finds there is
/// what that case's own load wrote.
class ReadOnlyLoadFixture : public HelixTestFixture {
  public:
    ReadOnlyLoadFixture() : config_path(guard_.dir.string() + "/settings.json") {}
    ~ReadOnlyLoadFixture() override {
        config.clear_path();
    }

    helix::ConfigDirGuard guard_{"read_only_load"};
    std::string config_path;
    Config config;
};

constexpr Config::LoadPolicy kReadOnly = Config::LoadPolicy::kReadOnly;

} // namespace

TEST_CASE_METHOD(ReadOnlyLoadFixture,
                 "Config: a read-only load leaves a file the app must still handle as it is",
                 "[config][read_only_load]") {
    struct Row {
        const char* name;
        std::string original; // empty: no file
    };
    const Row row =
        GENERATE(Row{"outdated", document_at(15).dump(2)},
                 Row{"newer build's", document_at(helix::kCurrentConfigVersion + 1).dump(2)},
                 Row{"corrupt", "{ this is not a JSON document"}, Row{"missing", ""});
    INFO(row.name);
    const bool present = !row.original.empty();
    if (present) {
        std::ofstream(config_path) << row.original;
    }

    config.init(config_path, kReadOnly);

    if (row.name == std::string("outdated")) {
        // In memory the reader still finds the calibration where the code reads it.
        REQUIRE(config.get<bool>("/input/calibration/valid", false));
        CHECK(config.get<int>("/config_version", 0) == 15);
    }
    CHECK(fs::exists(config_path) == present);
    CHECK(text_of(config_path) == row.original);
    CHECK_FALSE(fs::exists(config_path + ".corrupt"));

    // The crash dialog's backend tries to persist an invalidated calibration.
    CHECK_FALSE(invalidate_calibration(config));
    CHECK(fs::exists(config_path) == present);
    CHECK(text_of(config_path) == row.original);
}

TEST_CASE_METHOD(ReadOnlyLoadFixture,
                 "Config: a read-only load leaves the fresh-install marker to the app",
                 "[config][read_only_load]") {
    const std::string original = packaged_document().dump(2);
    std::ofstream(config_path) << original;
    const std::string marker =
        (guard_.dir / helix::app_constants::update::kFreshInstallMarker).string();
    std::ofstream(marker) << "fresh";

    config.init(config_path, kReadOnly);

    CHECK(fs::exists(marker));
    CHECK(text_of(config_path) == original);

    // The app's load is the one that consumes the marker.
    config.init(config_path);
    CHECK_FALSE(fs::exists(marker));
}

TEST_CASE_METHOD(ReadOnlyLoadFixture, "Config: a read-only load writes no rolling backup",
                 "[config][read_only_load]") {
    const std::string primary = helix::app_constants::update::config_backup_primary();
    const std::string fallback = helix::app_constants::update::config_backup_fallback();
    REQUIRE_FALSE(fs::exists(primary));
    std::ofstream(config_path) << document_at(helix::kCurrentConfigVersion).dump(2);

    config.init(config_path, kReadOnly);

    CHECK_FALSE(fs::exists(primary));
    CHECK_FALSE(fs::exists(fallback));

    // The app's load does write one, so these are the paths a backup lands at.
    config.init(config_path);
    CHECK(fs::exists(primary));
}

TEST_CASE("Config::init() end-to-end: chmod-000 config routes into corrupt-preserve",
          "[config][storage]") {
    if (::geteuid() == 0) {
        SKIP("Test requires non-root euid — root bypasses permission bits, chmod 000 still opens");
    }

    ConfigDirGuard guard("chmod000");
    std::string config_path = (guard.dir / "settings-test.json").string();
    {
        std::ofstream f(config_path);
        f << R"({"config_version": 19, "wizard_completed": true})";
    }
    REQUIRE(::chmod(config_path.c_str(), 0) == 0);

    helix::Config cfg;
    // Filename only — ConfigDirGuard's HELIX_CONFIG_DIR supplies the directory.
    cfg.init("settings-test.json");

    // Recovery path taken: the unreadable document was preserved for
    // diagnosis exactly as a corrupt/unparseable one would be. If this were
    // (incorrectly) treated as "absent", no .corrupt file would ever appear.
    REQUIRE(fs::exists(config_path + ".corrupt"));

    cfg.clear_path();
    ::chmod(config_path.c_str(), 0644);
}
