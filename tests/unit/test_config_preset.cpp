// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/mock_config_storage.h"
#include "config.h"
#include "test_helpers/config_migration_fixture.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

namespace helix {
class PresetConfigFixture {
  protected:
    Config config;
    std::string temp_dir;
    std::string saved_config_dir_;
    std::string saved_data_dir_;
    bool had_config_dir_ = false;
    bool had_data_dir_ = false;

    PresetConfigFixture() {
        // Per-process sandbox. The name must not be shared: the printer_database
        // symlink below is created inside it, and a copy_file fallback onto an
        // existing symlink writes THROUGH it, into whichever checkout that
        // symlink names. Two suites running from different worktrees at once
        // would otherwise rewrite each other's tracked assets/config copy.
        temp_dir = (fs::temp_directory_path() / ("helix_preset_test." + std::to_string(::getpid())))
                       .string();
        fs::create_directories(temp_dir + "/presets");
        fs::create_directories(temp_dir + "/assets/config/presets");

        // apply_preset_file resolves preset path via helix::find_readable, which
        // checks $HELIX_CONFIG_DIR first then falls back to
        // $HELIX_DATA_DIR/assets/config/. Point both env vars at temp_dir so
        // find_readable lands inside our sandbox.
        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        if (const char* prev = std::getenv("HELIX_DATA_DIR")) {
            saved_data_dir_ = prev;
            had_data_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);
        setenv("HELIX_DATA_DIR", temp_dir.c_str(), 1);

        // Ensure the shipped printer_database.json is reachable from the
        // sandboxed HELIX_DATA_DIR so DB-aware tests (e.g. preset → printer
        // type lookup) continue to work.
        std::error_code ec;
        fs::path real_db = fs::current_path() / "assets" / "config" / "printer_database.json";
        if (fs::exists(real_db)) {
            fs::path linked = fs::path(temp_dir) / "assets" / "config" / "printer_database.json";
            fs::create_symlink(real_db, linked, ec);
            if (ec) {
                fs::copy_file(real_db, linked, fs::copy_options::overwrite_existing, ec);
            }
        }

        // Set config path so apply_preset_file can find presets/ relative to it
        ConfigTestAccess::path(config) = temp_dir + "/settings.json";

        // Set active printer ID so df() returns the correct prefix
        ConfigTestAccess::active_printer_id(config) = "default";

        // Initialize with a v4 multi-printer structure
        ConfigTestAccess::data(config) = {
            {"preset", "ad5m"},
            {"language", "de"},
            {"active_printer_id", "default"},
            {"display", {{"animations_enabled", false}}},
            {"printers",
             {{"default",
               {{"moonraker_host", "127.0.0.1"},
                {"moonraker_port", 7125},
                {"printer_name", "My Printer"},
                {"wizard_completed", false},
                {"fans", {{"hotend", "heater_fan heat_fan"}, {"part", "fan_generic fanM106"}}},
                {"heaters", {{"bed", "heater_bed"}, {"hotend", "extruder"}}},
                {"temp_sensors", {{"bed", "heater_bed"}, {"hotend", "extruder"}}},
                {"hardware", {{"inventory", {{"heater_bed", "seen"}, {"extruder", "seen"}}}}}}}}}};
    }

    ~PresetConfigFixture() {
        // A failing REQUIRE reaches this while unwinding: the throwing overload
        // would terminate and bury the assertion.
        std::error_code rm_ec;
        fs::remove_all(temp_dir, rm_ec);
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
        if (had_data_dir_) {
            setenv("HELIX_DATA_DIR", saved_data_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_DATA_DIR");
        }
    }

    void write_preset(const std::string& name, const nlohmann::json& preset_json) {
        std::string path = temp_dir + "/presets/" + name + ".json";
        std::ofstream f(path);
        f << preset_json.dump(2);
    }

    /// Copy a preset HelixScreen actually ships into the sandbox, so a test can
    /// assert on the shipped data rather than on a hand-written stand-in.
    /// Runs from the repo root, like every other asset-reading test.
    void copy_shipped_preset(const std::string& name) {
        fs::path shipped = fs::current_path() / "assets" / "config" / "presets" / (name + ".json");
        INFO("reading " << shipped.string() << " (tests must run from the repo root)");
        REQUIRE(fs::exists(shipped));
        std::error_code ec;
        fs::copy_file(shipped, fs::path(temp_dir) / "presets" / (name + ".json"),
                      fs::copy_options::overwrite_existing, ec);
        REQUIRE_FALSE(ec);
    }

    json& printer_data() {
        return ConfigTestAccess::data(config)["printers"]["default"];
    }

    json& data() {
        return ConfigTestAccess::data(config);
    }
};
} // namespace helix

TEST_CASE_METHOD(PresetConfigFixture,
                 "Config::apply_preset_file does not overwrite user-entered moonraker host",
                 "[config][preset][regression]") {
    // Regression for the 127.0.0.1 persistence bug: the add-printer wizard's
    // Connection step saves the user's real Moonraker IP BEFORE the
    // Printer-Identify step applies the model preset. Preset "printer" blocks
    // hardcode "moonraker_host":"127.0.0.1", so merge_patch was clobbering the
    // user's entered IP, on next restart HelixScreen connected to localhost.
    // Connection settings are deployment-specific and must survive preset merge,
    // while all non-connection keys must still merge.
    // Connection wizard step already saved the user's real host/port.
    printer_data()["moonraker_host"] = "192.168.1.67";
    printer_data()["moonraker_port"] = 7125;
    printer_data()["wizard_completed"] = false;

    // Preset carries the offending 127.0.0.1 plus genuine hardware keys.
    json preset = {{"printer",
                    {{"moonraker_host", "127.0.0.1"},
                     {"moonraker_port", 7125},
                     {"fans", {{"chamber", "fan_generic chamber_fan"}}},
                     {"heaters", {{"bed", "heater_bed"}}}}}};
    write_preset("clobber_preset", preset);

    REQUIRE(config.apply_preset_file("clobber_preset") == true);

    auto& pd = printer_data();
    // The user-entered IP MUST survive the preset merge.
    REQUIRE(pd["moonraker_host"] == "192.168.1.67");
    // Non-connection keys still merge in.
    REQUIRE(pd["fans"]["chamber"] == "fan_generic chamber_fan");
    REQUIRE(pd["heaters"]["bed"] == "heater_bed");
}

TEST_CASE_METHOD(
    PresetConfigFixture,
    "Config::apply_preset_file takes the printer type from the database only when unset",
    "[config][preset]") {
    json preset = {{"printer", {{"heaters", {{"bed", "heater_bed"}}}}}};
    write_preset("ad5x", preset);
    SECTION("no type yet") {
        printer_data().erase("type");
        REQUIRE(config.apply_preset_file("ad5x") == true);
        REQUIRE(printer_data()["type"] == "FlashForge Adventurer 5X");
    }
    SECTION("a chosen type stays") {
        printer_data()["type"] = "Custom Voron";
        REQUIRE(config.apply_preset_file("ad5x") == true);
        REQUIRE(printer_data()["type"] == "Custom Voron");
    }
}

// Device-level display/input seeding is scoped to on-device installs
//
// A preset's top-level "display" and "input" blocks describe the PRINTER'S OWN
// PANEL, rotation, white balance, the touch calibration matrix. They are only
// correct when HelixScreen is the thing driving that panel. A separate host (a
// Pi with its own touchscreen, a desktop) that merely talks to the printer over
// the network must not inherit them.

/// TEST-NET-1 (RFC 5737). Guaranteed never assigned to a real interface, so
/// is_moonraker_on_same_host()'s getifaddrs() scan can't accidentally match it
/// on whatever machine CI runs on.
static constexpr const char* kRemoteTestHost = "192.0.2.10";

// A factory tarball bakes a preset into settings.json and no preset carries
// moonraker_host, so an unset host means on-device, not remote.
TEST_CASE_METHOD(PresetConfigFixture,
                 "Config::apply_preset_file seeds device display/input on the device",
                 "[config][preset][device-scope]") {
    const bool has_host = GENERATE(true, false);
    CAPTURE(has_host);
    if (has_host) {
        printer_data()["moonraker_host"] = "127.0.0.1";
    } else {
        printer_data().erase("moonraker_host");
    }

    json preset = {{"printer", {{"heaters", {{"bed", "heater_bed"}}}}},
                   {"display", {{"rotate", 270}, {"rotation_probed", true}}},
                   {"input", {{"jitter_threshold", 7}}}};
    write_preset("device_preset", preset);

    REQUIRE(config.apply_preset_file("device_preset") == true);

    REQUIRE(data()["display"]["rotate"] == 270);
    REQUIRE(data()["display"]["rotation_probed"] == true);
    REQUIRE(data()["display"]["animations_enabled"] == false); // preserved
    REQUIRE(config.get<int>("/input/jitter_threshold", 0) == 7);
}

TEST_CASE_METHOD(PresetConfigFixture,
                 "Config::apply_preset_file takes a preset's sound default on the device only",
                 "[config][preset][device-scope]") {
    json preset = {{"printer", {{"heaters", {{"bed", "heater_bed"}}}}}, {"sounds_enabled", false}};
    write_preset("quiet_preset", preset);

    data()["sounds_enabled"] = true;
    printer_data()["moonraker_host"] = "127.0.0.1";
    REQUIRE(config.apply_preset_file("quiet_preset") == true);
    CHECK(data()["sounds_enabled"] == false);

    // A separate host plays through its own speaker, never the printer's beeper. The
    // printer here has not had the preset merged yet, as on its first connect.
    data()["sounds_enabled"] = true;
    printer_data()["moonraker_host"] = kRemoteTestHost;
    printer_data().erase(helix::wizard::kPresetApplied);
    REQUIRE(config.apply_preset_file("quiet_preset") == true);
    CHECK(data()["sounds_enabled"] == true);
}

TEST_CASE_METHOD(PresetConfigFixture,
                 "The shipped KlipperMod AD5M Pro preset starts with sound off",
                 "[config][preset][device-scope]") {
    // Its only sound backend is M300, which pauses the toolhead mid-print.
    copy_shipped_preset("ad5m_pro");
    data()["sounds_enabled"] = true;
    printer_data()["moonraker_host"] = "127.0.0.1";

    REQUIRE(config.apply_preset_file("ad5m_pro") == true);
    CHECK(data()["sounds_enabled"] == false);
}

// The creator5 presets give each fd_ex head switch the runout role and name the
// head it watches in "lane": the names encode no head, and without the lane a
// switch cannot speak for its own head in the pre-print check
// (prestonbrown/helixscreen#1714). mutate-diff does not mutate assets/*.json,
// which leaves this the only guard over that data.
static void check_fd_ex_runout_lanes(const nlohmann::json& sensors) {
    int switches = 0;
    for (const auto& sensor : sensors) {
        const std::string klipper_name = sensor.at("klipper_name").get<std::string>();
        const std::string prefix = "filament_switch_sensor fd_ex";
        if (klipper_name.rfind(prefix, 0) != 0) {
            continue;
        }
        ++switches;
        INFO(klipper_name);
        CHECK(sensor.at("role").get<std::string>() == "runout");
        CHECK(sensor.value("lane", -1) == std::stoi(klipper_name.substr(prefix.size())));
    }
    // The loop must have seen the four head switches, not an empty array.
    REQUIRE(switches == 4);
}

TEST_CASE_METHOD(PresetConfigFixture,
                 "creator5 presets give each fd_ex switch the runout role for its own head",
                 "[config][preset][creator5]") {
    const std::string name = GENERATE("creator5", "creator5_pro");
    CAPTURE(name);
    copy_shipped_preset(name);
    REQUIRE(config.apply_preset_file(name) == true);

    auto& pd = printer_data();
    REQUIRE(pd.contains("filament_sensors"));
    check_fd_ex_runout_lanes(pd["filament_sensors"]["sensors"]);

    // The Pro's chamber heater is what separates it from the Creator 5.
    if (name == "creator5_pro") {
        REQUIRE(pd["heaters"].value("chamber", "") == "heater_generic chamber_heater");
    }
}

// apply_preset_file post-wizard migration 2: default_macros

namespace {

constexpr const char* kStaleK2Cooldown = "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0\n"
                                         "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=0\n"
                                         "SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET=0";

/// The cooldown text the sandboxed copy of k2.json currently ships, so these
/// tests track the shipped preset instead of a second hardcoded copy of it.
std::string current_k2_cooldown_text(const std::string& temp_dir) {
    std::ifstream in(temp_dir + "/presets/k2.json");
    json preset = json::parse(in);
    return preset["printer"]["default_macros"]["cooldown"].get<std::string>();
}

/// A filament_sensors block already at the role the shipped k2 preset wants,
/// so migration 1 finds nothing to do and these tests isolate migration 2.
json matching_k2_filament_sensors() {
    return {{"master_enabled", true},
            {"sensors",
             {{{"enabled", true},
               {"klipper_name", "filament_switch_sensor filament_sensor"},
               {"role", "runout"},
               {"type", "switch"}}}}};
}

} // namespace

TEST_CASE_METHOD(PresetConfigFixture,
                 "Config::apply_preset_file never touches a customized default_macros.cooldown",
                 "[config][preset][macros]") {
    copy_shipped_preset("k2");
    printer_data()["wizard_completed"] = true;
    printer_data()["filament_sensors"] = matching_k2_filament_sensors();
    printer_data()["default_macros"]["cooldown"] = "MY_CUSTOM_COOLDOWN_MACRO";

    config.apply_preset_file("k2");

    REQUIRE(printer_data()["default_macros"]["cooldown"] == "MY_CUSTOM_COOLDOWN_MACRO");
}

TEST_CASE_METHOD(PresetConfigFixture,
                 "Config::apply_preset_file's default_macros migration is idempotent",
                 "[config][preset][macros]") {
    copy_shipped_preset("k2");
    printer_data()["wizard_completed"] = true;
    printer_data()["filament_sensors"] = matching_k2_filament_sensors();
    printer_data()["default_macros"]["cooldown"] = kStaleK2Cooldown;

    const std::string current_text = current_k2_cooldown_text(temp_dir);

    REQUIRE(config.apply_preset_file("k2") == true);
    REQUIRE(printer_data()["default_macros"]["cooldown"] == current_text);

    // Second run: the stored text now equals the current one, not the stale
    // one, so there is nothing left to migrate.
    REQUIRE(config.apply_preset_file("k2") == false);
    REQUIRE(printer_data()["default_macros"]["cooldown"] == current_text);
}

// A printer whose wizard has not completed can still be given another preset (the
// wizard's type step, picked again): only the preset already merged is held back.
TEST_CASE_METHOD(PresetConfigFixture,
                 "a printer not yet provisioned takes a different preset whole",
                 "[config][preset][1888]") {
    write_preset("first", {{"preset", "first"}, {"printer", {{"fans", {{"part", "fan"}}}}}});
    write_preset("second",
                 {{"preset", "second"}, {"printer", {{"fans", {{"part", "fan_generic part"}}}}}});

    REQUIRE(config.apply_preset_file("first"));
    REQUIRE(printer_data()["fans"]["part"] == "fan");
    REQUIRE(config.apply_preset_file("second"));
    CHECK(printer_data()["fans"]["part"] == "fan_generic part");

    // The same preset again only fills in what the printer lacks.
    printer_data()["fans"]["part"] = "fan_generic mine";
    CHECK_FALSE(config.apply_preset_file("second"));
    CHECK(printer_data()["fans"]["part"] == "fan_generic mine");
}

// Moving between stock firmware and its _zmod variant is a different printer to the
// preset: the newly picked one merges whole once and becomes the applied preset.
TEST_CASE_METHOD(PresetConfigFixture, "a firmware switch merges the other variant once",
                 "[config][preset][1888]") {
    write_preset("fam", {{"preset", "fam"}, {"printer", {{"fans", {{"part", "fan"}}}}}});
    write_preset("fam_zmod", {{"preset", "fam_zmod"},
                              {"printer", {{"fans", {{"part", "fan_generic fanM106"}}}}}});

    const char* from = GENERATE("fam", "fam_zmod");
    const std::string to = std::string(from) == "fam" ? "fam_zmod" : "fam";
    const std::string to_part = to == "fam" ? "fan" : "fan_generic fanM106";
    CAPTURE(from);
    printer_data()[helix::wizard::kPresetApplied] = from;
    printer_data()["fans"]["part"] = "fan_generic mine";

    CHECK(config.apply_preset_file(to));
    CHECK(printer_data()["fans"]["part"] == to_part);
    CHECK(printer_data()[helix::wizard::kPresetApplied] == to);

    // Once merged, the same pick only fills in.
    printer_data()["fans"]["part"] = "fan_generic mine";
    CHECK_FALSE(config.apply_preset_file(to));
    CHECK(printer_data()["fans"]["part"] == "fan_generic mine");
}

// A filament sensor role the user chose stays on every connect, "none" included, and a
// connect with nothing to fill writes nothing.
TEST_CASE_METHOD(PresetConfigFixture,
                 "a filament sensor the user set to none stays none and nothing is saved",
                 "[config][preset][1888]") {
    const json runout = {{"klipper_name", "filament_switch_sensor fs"}, {"role", "runout"}};
    write_preset("sensored", {{"preset", "sensored"},
                              {"printer", {{"filament_sensors", {{"sensors", {runout}}}}}}});
    printer_data()["wizard_completed"] = true;
    auto store = std::make_unique<helix::test::MockConfigStorage>();
    auto* writes = store.get();
    ConfigTestAccess::storage(config) = std::move(store);
    ConfigTestAccess::storage_is_default(config) = false;

    SECTION("chosen by the user") {
        printer_data()["filament_sensors"]["sensors"] =
            json::array({{{"klipper_name", "filament_switch_sensor fs"},
                          {"role", "none"},
                          {helix::wizard::kSensorRoleUserSet, true}}});
        CHECK_FALSE(config.apply_preset_file("sensored"));
        CHECK(printer_data()["filament_sensors"]["sensors"][0]["role"] == "none");
        CHECK(writes->store_calls == 0);
    }
    SECTION("never chosen") {
        printer_data()["filament_sensors"]["sensors"] =
            json::array({{{"klipper_name", "filament_switch_sensor fs"}, {"role", "none"}}});
        CHECK(config.apply_preset_file("sensored"));
        CHECK(printer_data()["filament_sensors"]["sensors"][0]["role"] == "runout");
        CHECK(writes->store_calls == 1);
    }
}

// The preset marker is per printer (#1162). Config::init() lifts a root-level one into
// the active printer at any config_version: the installer writes the root key with
// setdefault() on --update too.

namespace {

class TwoPrinterPresetFixture : public HelixTestFixture {
  protected:
    Config config;

    TwoPrinterPresetFixture() {
        ConfigTestAccess::data(config) = {{"config_version", kCurrentConfigVersion},
                                          {"active_printer_id", "printer-a"},
                                          {"printers",
                                           {{"printer-a", {{"moonraker_host", "192.168.1.10"}}},
                                            {"printer-b", {{"moonraker_host", "192.168.1.11"}}}}}};
        ConfigTestAccess::active_printer_id(config) = "printer-a";
    }
};

TEST_CASE_METHOD(TwoPrinterPresetFixture, "Config::clear_preset also drops a legacy root marker",
                 "[config][preset][multi-printer]") {
    // Application::reset_wizard_state() calls clear_preset() so a wrong
    // install-time seed is recoverable. If a root marker survived, the next
    // boot's lift_root_preset() would put the preset straight back.
    ConfigTestAccess::data(config)["preset"] = "ad5x";
    config.set_preset("ad5m");

    config.clear_preset();

    CHECK_FALSE(config.has_preset());
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
}

class RootPresetLiftFixture : public HelixTestFixture, public helix::test::ConfigMigrationFixture {
  protected:
    json read_back() const {
        return json::parse(std::ifstream(config_path));
    }

    // Two printers, "printer-b" active, plus whatever extra root keys are given.
    static json two_printers(const json& extra_root, const json& printer_b_extra = json::object()) {
        json printer_b = {{"moonraker_host", "192.168.1.11"}, {"wizard_completed", true}};
        printer_b.update(printer_b_extra);
        json c = {{"config_version", kCurrentConfigVersion},
                  {"active_printer_id", "printer-b"},
                  {"printers",
                   {{"printer-a", {{"moonraker_host", "192.168.1.10"}, {"preset", "ad5m"}}},
                    {"printer-b", printer_b}}}};
        c.update(extra_root);
        return c;
    }
};

TEST_CASE_METHOD(RootPresetLiftFixture,
                 "Config: legacy root preset lifts into the active printer only",
                 "[config][preset][multi-printer][migration]") {
    // config_version is already current: this is the installer --update shape,
    // which no `version < N` gate would ever reach.
    write_and_init(two_printers({{"preset", "qidi_q2"}}));

    // Active printer (b) gains the lifted marker...
    CHECK(config.get_active_printer_id() == "printer-b");
    CHECK(config.has_preset());
    CHECK(config.get_preset() == "qidi_q2");

    // ...printer-a keeps its own, unchanged.
    REQUIRE(config.set_active_printer("printer-a"));
    CHECK(config.get_preset() == "ad5m");

    // The root key is gone, in memory and on disk. Leaving it would let a
    // subsequent clear_preset() be silently undone by the next boot's lift.
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
    json on_disk = read_back();
    CHECK_FALSE(on_disk.contains("preset"));
    CHECK(on_disk["printers"]["printer-b"]["preset"] == "qidi_q2");
    CHECK(on_disk["printers"]["printer-a"]["preset"] == "ad5m");
}

TEST_CASE_METHOD(RootPresetLiftFixture,
                 "Config: lift never overwrites a preset the printer already has",
                 "[config][preset][multi-printer][migration]") {
    // A stale root marker (installer setdefault after the user configured this
    // printer) must lose to the per-printer value, not clobber it.
    write_and_init(two_printers({{"preset", "ad5x"}}, {{"preset", "qidi_q2"}}));

    CHECK(config.get_preset() == "qidi_q2");
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
}

TEST_CASE_METHOD(PresetConfigFixture,
                 "Config::apply_preset_file skips device display/input for a remote printer",
                 "[config][preset][device-scope]") {
    // HelixScreen is running somewhere else and talking to this printer over the
    // network — e.g. a Pi with its own touchscreen that detected a Centauri Carbon.
    printer_data()["moonraker_host"] = kRemoteTestHost;

    json preset = {
        {"printer", {{"heaters", {{"bed", "heater_bed"}}}}},
        {"display", {{"rotate", 270}, {"rotation_probed", true}, {"r_gain", 90}}},
        {"input",
         {{"jitter_threshold", 7}, {"calibration", {{"valid", true}, {"a", 1.66}, {"e", 1.76}}}}}};
    write_preset("remote_preset", preset);

    REQUIRE(config.apply_preset_file("remote_preset") == true);

    // The printer's own hardware still merges — that block is about the printer.
    REQUIRE(printer_data()["heaters"]["bed"] == "heater_bed");

    // The host's screen is untouched: no rotation, no probe suppression, no gains.
    REQUIRE_FALSE(data()["display"].contains("rotate"));
    REQUIRE_FALSE(data()["display"].contains("rotation_probed"));
    REQUIRE_FALSE(data()["display"].contains("r_gain"));
    // Keys the host already had survive.
    REQUIRE(data()["display"]["animations_enabled"] == false);

    // Touch calibration from a foreign panel would make this screen unusable.
    REQUIRE(config.get<bool>("/input/calibration/valid", false) == false);
    REQUIRE_FALSE(data().contains("input"));
}

} // namespace
