// SPDX-License-Identifier: GPL-3.0-or-later

// A binary that only reads the config (the watchdog's crash dialog) loads
// with LoadPolicy::kReadOnly. It runs no versioned migration and saves
// nothing, so the file stays as it is until the app migrates it, whatever
// such a binary does afterwards.

#include "app_constants.h"
#include "config.h"
#include "helix_test_fixture.h"
#include "json_utils.h"
#include "test_helpers/config_dir_guard.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

nlohmann::json document_on_disk(const std::string& path) {
    return nlohmann::json::parse(text_of(path), nullptr, false);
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

TEST_CASE_METHOD(ReadOnlyLoadFixture, "Config: a read-only load leaves an outdated file as it is",
                 "[config][read_only_load]") {
    const std::string original = document_at(15).dump(2);
    std::ofstream(config_path) << original;

    config.init(config_path, kReadOnly);

    // In memory the reader still finds the calibration where the code reads it.
    REQUIRE(config.get<bool>("/input/calibration/valid", false));
    CHECK(config.get<int>("/config_version", 0) == 15);
    CHECK(text_of(config_path) == original);

    // The crash dialog's backend tries to persist an invalidated calibration.
    CHECK_FALSE(invalidate_calibration(config));
    CHECK(text_of(config_path) == original);
}

TEST_CASE_METHOD(ReadOnlyLoadFixture,
                 "Config: a read-only load still saves a file that was already current",
                 "[config][read_only_load]") {
    std::ofstream(config_path) << document_at(helix::kCurrentConfigVersion).dump(2);
    config.init(config_path, kReadOnly);

    REQUIRE(invalidate_calibration(config));

    const nlohmann::json on_disk = document_on_disk(config_path);
    REQUIRE(on_disk.is_object());
    const nlohmann::json* input = helix::json_util::find_object(on_disk, "input");
    REQUIRE(input != nullptr);
    const nlohmann::json* calibration = helix::json_util::find_object(*input, "calibration");
    REQUIRE(calibration != nullptr);
    CHECK(helix::json_util::safe_bool(*calibration, "valid", true) == false);
}

TEST_CASE_METHOD(ReadOnlyLoadFixture,
                 "Config: a read-only load refuses to save over a newer build's file",
                 "[config][read_only_load]") {
    const std::string original = document_at(helix::kCurrentConfigVersion + 1).dump(2);
    std::ofstream(config_path) << original;

    config.init(config_path, kReadOnly);

    CHECK_FALSE(invalidate_calibration(config));
    CHECK(text_of(config_path) == original);
}

TEST_CASE_METHOD(ReadOnlyLoadFixture, "Config: a read-only load leaves a corrupt file where it is",
                 "[config][read_only_load]") {
    const std::string original = "{ this is not a JSON document";
    std::ofstream(config_path) << original;

    config.init(config_path, kReadOnly);

    CHECK_FALSE(fs::exists(config_path + ".corrupt"));
    CHECK(text_of(config_path) == original);
    CHECK_FALSE(invalidate_calibration(config));
    CHECK(text_of(config_path) == original);
}

TEST_CASE_METHOD(ReadOnlyLoadFixture, "Config: a read-only load of a missing config creates none",
                 "[config][read_only_load]") {
    REQUIRE_FALSE(fs::exists(config_path));

    config.init(config_path, kReadOnly);

    CHECK_FALSE(fs::exists(config_path));
    CHECK_FALSE(invalidate_calibration(config));
    CHECK_FALSE(fs::exists(config_path));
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

TEST_CASE_METHOD(ReadOnlyLoadFixture,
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
