// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * The fixtures below follow the U1's table files under the config root
 * (snapmaker/filament_para_*.json): one flat JSON object per nozzle config,
 * whose keys are spelled {vendor}_{main_type}_{sub_type}_{field}. The five
 * files list overlapping subsets of the materials, so capture merges them into
 * the union. Every file also carries keys the temperature table does not own
 * (print_temp, flow_k*, vol_speed, is_soft, version, the flow ceilings,
 * process_*), which the parser must skip.
 */
#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "active_material_provider.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "filament_op_slot_resolver.h"
#include "filament_temperature_source.h"
#include "http_request_epoch.h"
#include "material_settings_manager.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using filament_temps::FilamentKey;

namespace {

/// The 0.4 standard nozzle's table: seven materials, all vendor generic,
/// hyphenated main types (PETG-CF, PA6-CF) and one space-bearing sub type
/// (TPU 95A HF).
const char* kStandard04 = R"({"version": "1.0.0", "hard_filaments_max_flow_k": 0.4,
    "soft_filaments_max_flow_k": 0.6,
    "generic_PLA_generic_load_temp": 250, "generic_PLA_generic_unload_temp": 250,
    "generic_PETG_generic_load_temp": 270, "generic_PETG_generic_unload_temp": 270,
    "generic_ABS_generic_load_temp": 280, "generic_ABS_generic_unload_temp": 280,
    "generic_ASA_generic_load_temp": 280, "generic_ASA_generic_unload_temp": 280,
    "generic_PETG-CF_generic_load_temp": 270, "generic_PETG-CF_generic_unload_temp": 270,
    "generic_TPU_95A HF_load_temp": 250, "generic_TPU_95A HF_unload_temp": 250,
    "generic_PA6-CF_generic_load_temp": 290, "generic_PA6-CF_generic_unload_temp": 290,
    "generic_TPU_95A HF_is_soft": true})";

/// Another nozzle config's table: PLA at a different load temperature with
/// no unload field, plus a material the 0.4 table does not carry.
const char* kStandard02 = R"({"version": "1.0.0",
    "generic_PLA_generic_load_temp": 230,
    "generic_PETG-HF_generic_load_temp": 260, "generic_PETG-HF_generic_unload_temp": 260})";

/// The high-flow nozzle's table: one material only it lists.
const char* kHighFlow04 = R"({"version": "1.0.0",
    "generic_PLA_HF_load_temp": 240, "generic_PLA_HF_unload_temp": 235})";

/// Wipes both the published firmware table and any staged user override, so a
/// case never reads what a previous case stored. Same pattern as
/// test_active_material_provider.cpp's OverrideFixture.
struct FilamentTempsFixture {
    FilamentTempsFixture() {
        filament_temps::clear_filament_temperatures();
    }
    ~FilamentTempsFixture() {
        filament_temps::clear_filament_temperatures();
        auto& mgr = MaterialSettingsManager::instance();
        for (const char* name : {"PETG", "PLA"}) {
            if (mgr.has_override(name)) {
                mgr.clear_override(name);
            }
        }
    }

    void store_captured_table() const {
        auto table = filament_temps::parse_filament_temperatures(kStandard04);
        REQUIRE(!table.empty());
        filament_temps::store_filament_temperatures(table);
    }
};

SlotInfo slot(const char* brand, const char* material, const char* sub_type) {
    SlotInfo s;
    s.brand = brand;
    s.material = material;
    s.spool_name = sub_type; // carries SUB_TYPE on the firmwares in the table
    return s;
}

} // namespace

TEST_CASE("filament-temps parse: malformed or non-object files yield an empty map, never a throw",
          "[snapmaker][filament-temps]") {
    // Truncated mid-object, as an interrupted write would leave it.
    CHECK(filament_temps::parse_filament_temperatures(
              R"({"version": "1.0.0", "generic_PLA_generic_load_temp": 25)")
              .empty());
    // The console's Python-dict spelling is not JSON.
    CHECK(filament_temps::parse_filament_temperatures(
              "{'generic_PLA_generic_load_temp': 250, 'generic_PLA_generic_is_soft': False}")
              .empty());
    CHECK(filament_temps::parse_filament_temperatures(R"([{"generic_PLA_generic_load_temp": 250}])")
              .empty());
    CHECK(filament_temps::parse_filament_temperatures("250").empty());
    CHECK(filament_temps::parse_filament_temperatures("<html>404 Not Found</html>").empty());
    CHECK(filament_temps::parse_filament_temperatures("").empty());
}

// merge_filament_temperatures() — one dict per nozzle config, union is the table

TEST_CASE("filament-temps merge: two table files yield the union", "[snapmaker][filament-temps]") {
    auto table = filament_temps::parse_filament_temperatures(kStandard04);
    REQUIRE(table.size() == 7);

    // A second nozzle config's file: PLA again (load only, at another value)
    // plus a material the first file does not carry.
    auto line = filament_temps::parse_filament_temperatures(kStandard02);
    REQUIRE(line.size() == 2);

    filament_temps::merge_filament_temperatures(table, line);
    REQUIRE(table.size() == 8);

    auto hf = table.find(FilamentKey{"generic", "petg-hf", "generic"});
    REQUIRE(hf != table.end());
    CHECK(hf->second.load_c.value() == 260);
    CHECK(hf->second.unload_c.value() == 260);

    // A leaf both files list keeps the first file's values, and the second
    // file's missing unload_temp does not erase what the first supplied.
    auto pla = table.find(FilamentKey{"generic", "pla", "generic"});
    REQUIRE(pla != table.end());
    CHECK(pla->second.load_c.value() == 250);
    CHECK(pla->second.unload_c.value() == 250);
}

// Capability questions over PrinterDiscovery

TEST_CASE("filament-temps capability: keyed on the filament_parameters object",
          "[snapmaker][filament-temps]") {
    PrinterDiscovery hw;
    CHECK_FALSE(filament_temps::firmware_publishes_filament_temperatures(hw));
    CHECK(filament_temps::filament_temperature_root(hw).empty());
    CHECK(filament_temps::filament_temperature_files(hw).empty());

    hw.parse_objects(nlohmann::json::array({"extruder", "filament_parameters"}));
    CHECK(filament_temps::firmware_publishes_filament_temperatures(hw));
    CHECK(filament_temps::filament_temperature_root(hw) == "config");
    CHECK(filament_temps::filament_temperature_files(hw) ==
          std::vector<std::string>{"snapmaker/filament_para_standard_04.json",
                                   "snapmaker/filament_para_standard_02.json",
                                   "snapmaker/filament_para_standard_06.json",
                                   "snapmaker/filament_para_standard_08.json",
                                   "snapmaker/filament_para_high_flow_04.json"});

    PrinterDiscovery other;
    other.parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    CHECK_FALSE(filament_temps::firmware_publishes_filament_temperatures(other));
    CHECK(filament_temps::filament_temperature_files(other).empty());
}

// capture_on_connect(): the table files, read over the file API

namespace {

PrinterDiscovery u1_hardware() {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "filament_parameters"}));
    return hw;
}

/// Records every download and serves the injected config root.
class RecordingTransfers : public MoonrakerFileTransferAPIMock {
  public:
    using MoonrakerFileTransferAPIMock::MoonrakerFileTransferAPIMock;

    void download_file(const std::string& root, const std::string& path, StringCallback on_success,
                       ErrorCallback on_error) override {
        requests.push_back(root + ":" + path);
        MoonrakerFileTransferAPIMock::download_file(root, path, std::move(on_success),
                                                    std::move(on_error));
    }

    std::vector<std::string> requests;
};

struct CaptureFixture : FilamentTempsFixture {
    MoonrakerClientMock client;
    RecordingTransfers transfers{client, "http://mock:7125"};
};

} // namespace

TEST_CASE_METHOD(CaptureFixture,
                 "filament-temps capture: a missing or invalid file leaves the others published",
                 "[snapmaker][filament-temps][capture]") {
    // 0.4 is unparseable, 0.2 is absent, 0.6 is not an object: the high-flow
    // and 0.8 files still publish.
    transfers.set_config_files({
        {"snapmaker/filament_para_standard_04.json", R"({"generic_PLA_generic_load_temp": )"},
        {"snapmaker/filament_para_standard_06.json", "[]"},
        {"snapmaker/filament_para_standard_08.json", kStandard02},
        {"snapmaker/filament_para_high_flow_04.json", kHighFlow04},
    });
    filament_temps::capture_on_connect(transfers, u1_hardware());
    REQUIRE(transfers.requests.size() == 5);

    auto pla = filament_temps::lookup_filament_temperatures(slot("Generic", "PLA", "generic"));
    REQUIRE(pla.has_value());
    CHECK(pla->load_c.value() == 230); // from the 0.8 slot's kStandard02
    CHECK_FALSE(pla->unload_c.has_value());
    auto pla_hf = filament_temps::lookup_filament_temperatures(slot("Generic", "PLA", "HF"));
    REQUIRE(pla_hf.has_value());
    CHECK(pla_hf->load_c.value() == 240);
}

TEST_CASE_METHOD(CaptureFixture,
                 "filament-temps capture: no readable file publishes nothing and keeps the DB",
                 "[snapmaker][filament-temps][capture]") {
    // A table from an earlier connection must not survive this one.
    store_captured_table();
    // A config root holding none of the table files.
    transfers.set_config_files({{"printer.cfg", "[extruder]\n"}});
    filament_temps::capture_on_connect(transfers, u1_hardware());

    REQUIRE(transfers.requests.size() == 5);
    CHECK_FALSE(filament_temps::lookup_filament_temperatures(slot("Generic", "PLA", "generic"))
                    .has_value());
    const auto db = filament::find_material("PLA");
    REQUIRE(db.has_value());
    SlotInfo pla_lane = slot("Snapmaker", "PLA", "SnapSpeed");
    auto t = helix::ui::resolve_load_preheat_material(0, &pla_lane, nullptr);
    REQUIRE(t.has_value());
    CHECK(t->temp_c == db->nozzle_recommended());
}

TEST_CASE_METHOD(CaptureFixture,
                 "filament-temps capture: a printer without the table reads no files",
                 "[snapmaker][filament-temps][capture]") {
    store_captured_table();
    transfers.set_config_files({{"snapmaker/filament_para_standard_04.json", kStandard04}});
    PrinterDiscovery voron;
    voron.parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    filament_temps::capture_on_connect(transfers, voron);

    CHECK(transfers.requests.empty());
    // The previous printer's table is gone.
    CHECK_FALSE(filament_temps::lookup_filament_temperatures(slot("Generic", "PLA", "generic"))
                    .has_value());
}

namespace {

/// Holds every download until the test answers it, so replies can arrive in any
/// order and after the REST epoch moves.
class HeldTransfers : public MoonrakerFileTransferAPIMock {
  public:
    using MoonrakerFileTransferAPIMock::MoonrakerFileTransferAPIMock;

    struct Held {
        std::string path;
        StringCallback on_success;
        ErrorCallback on_error;
    };

    void download_file(const std::string&, const std::string& path, StringCallback on_success,
                       ErrorCallback on_error) override {
        held.push_back({path, std::move(on_success), std::move(on_error)});
    }

    /// Answer every held request in reverse order of arrival.
    void answer_in_reverse(const std::map<std::string, std::string>& files) {
        for (auto it = held.rbegin(); it != held.rend(); ++it) {
            auto file = files.find(it->path);
            if (file != files.end()) {
                it->on_success(file->second);
            } else {
                it->on_error(MoonrakerError::file_not_found("download_file", it->path));
            }
        }
        held.clear();
    }

    std::vector<Held> held;
};

struct HeldCaptureFixture : FilamentTempsFixture {
    MoonrakerClientMock client;
    HeldTransfers transfers{client, "http://mock:7125"};
    const std::map<std::string, std::string> files = {
        {"snapmaker/filament_para_standard_04.json", kStandard04},
        {"snapmaker/filament_para_standard_02.json", kStandard02},
        {"snapmaker/filament_para_high_flow_04.json", kHighFlow04},
    };
};

} // namespace

TEST_CASE_METHOD(HeldCaptureFixture,
                 "filament-temps capture: every table file merges in file order",
                 "[snapmaker][filament-temps][capture]") {
    filament_temps::capture_on_connect(transfers, u1_hardware());
    const char* const order[] = {"standard_04", "standard_02", "standard_06", "standard_08",
                                 "high_flow_04"};
    REQUIRE(transfers.held.size() == 5);
    for (size_t i = 0; i < 5; ++i) {
        CHECK(transfers.held[i].path ==
              std::string("snapmaker/filament_para_") + order[i] + ".json");
    }
    // Nothing publishes until the last reply settles.
    CHECK_FALSE(filament_temps::lookup_filament_temperatures(slot("Generic", "PLA", "generic"))
                    .has_value());

    transfers.answer_in_reverse(files);

    // standard_04 answers last but still leads: its PLA 250 beats standard_02's 230.
    const struct {
        const char* material;
        const char* sub;
        int load;
    } rows[] = {{"PLA", "generic", 250}, {"PETG-HF", "x", 260}, {"PLA", "HF", 240}};
    for (const auto& row : rows) {
        CAPTURE(row.material, row.sub);
        auto t =
            filament_temps::lookup_filament_temperatures(slot("Generic", row.material, row.sub));
        REQUIRE(t.has_value());
        CHECK(t->load_c.value() == row.load);
    }
}

TEST_CASE_METHOD(
    HeldCaptureFixture,
    "filament-temps capture: replies landing after REST moved leave the next table alone",
    "[snapmaker][filament-temps][capture]") {
    filament_temps::capture_on_connect(transfers, u1_hardware());
    REQUIRE(transfers.held.size() == 5);

    // REST moves to the next printer, whose own table is already published.
    helix::http_epoch::advance();
    store_captured_table();
    transfers.answer_in_reverse(files);

    // The late replies neither replace the next printer's table nor add to it:
    // PLA HF falls through to the next table's generic PLA, not the stale 240.
    auto pla_hf = filament_temps::lookup_filament_temperatures(slot("Generic", "PLA", "HF"));
    REQUIRE(pla_hf.has_value());
    CHECK(pla_hf->load_c.value() == 250);
}

// The one consumer: load preheat

TEST_CASE_METHOD(FilamentTempsFixture,
                 "load preheat: the firmware's load temp beats the DB midpoint",
                 "[snapmaker][filament-temps][filament][preheat]") {
    const auto db = filament::find_material("PLA");
    REQUIRE(db.has_value());

    // Without a published table the resolver answers the DB midpoint.
    SlotInfo pla_lane = slot("Snapmaker", "PLA", "SnapSpeed");
    auto t = helix::ui::resolve_load_preheat_material(0, &pla_lane, nullptr);
    REQUIRE(t.has_value());
    CHECK(t->temp_c == db->nozzle_recommended());

    store_captured_table();
    t = helix::ui::resolve_load_preheat_material(0, &pla_lane, nullptr);
    REQUIRE(t.has_value());
    CHECK(t->temp_c == 250); // the firmware's own load temperature for this spool
}
