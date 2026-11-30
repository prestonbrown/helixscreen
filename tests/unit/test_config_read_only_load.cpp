// SPDX-License-Identifier: GPL-3.0-or-later

// A binary that only reads the config (the splash, the watchdog's crash dialog)
// loads with LoadPolicy::kReadOnly. The file then stays as it is until the app
// migrates it, whatever such a binary does afterwards.

#include "config.h"
#include "json_utils.h"
#include "test_helpers/config_migration_fixture.h"

#include <fstream>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

using helix::Config;
using helix::test::ConfigMigrationFixture;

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

/// What the display backend does when it invalidates a stale calibration.
/// Returns what its save() returned.
bool invalidate_calibration(Config& config) {
    config.set<bool>("/input/calibration/valid", false);
    config.set<bool>("/input/calibration/recheck_pending", false);
    return config.save();
}

nlohmann::json document_on_disk(const std::string& path) {
    return nlohmann::json::parse(text_of(path), nullptr, false);
}

} // namespace

TEST_CASE_METHOD(ConfigMigrationFixture,
                 "Config: a read-only load leaves an outdated file as it is",
                 "[config][read_only_load]") {
    const std::string original = document_at(15).dump(2);
    std::ofstream(config_path) << original;

    config.init(config_path, Config::LoadPolicy::kReadOnly);

    // In memory the reader still finds the calibration where the code reads it.
    REQUIRE(config.get<bool>("/input/calibration/valid", false));
    CHECK(config.get<int>("/config_version", 0) == 15);
    CHECK(text_of(config_path) == original);

    // The crash dialog's backend tries to persist an invalidated calibration.
    CHECK_FALSE(invalidate_calibration(config));
    CHECK(text_of(config_path) == original);
}

TEST_CASE_METHOD(ConfigMigrationFixture,
                 "Config: a read-only load still saves a file that was already current",
                 "[config][read_only_load]") {
    std::ofstream(config_path) << document_at(helix::kCurrentConfigVersion).dump(2);
    config.init(config_path, Config::LoadPolicy::kReadOnly);

    REQUIRE(invalidate_calibration(config));

    const nlohmann::json on_disk = document_on_disk(config_path);
    REQUIRE(on_disk.is_object());
    const nlohmann::json* valid =
        helix::json_util::find_path(on_disk, "input", "calibration", "valid");
    REQUIRE(valid != nullptr);
    CHECK(*valid == false);
}

TEST_CASE_METHOD(ConfigMigrationFixture,
                 "Config: the default load migrates an outdated file and saves it",
                 "[config][read_only_load]") {
    const std::string original = document_at(15).dump(2);
    std::ofstream(config_path) << original;

    config.init(config_path);

    const std::string written = text_of(config_path);
    const nlohmann::json on_disk = nlohmann::json::parse(written, nullptr, false);
    REQUIRE(on_disk.is_object());
    CHECK(written != original);
    CHECK(helix::json_util::safe_int(on_disk, "config_version", 0) == helix::kCurrentConfigVersion);
}
