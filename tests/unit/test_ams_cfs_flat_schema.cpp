// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// CFS flat-schema parse tests.
//
// Community Kalico ports of the K2 (Jacob10383/kalico,
// klippy/extras/box.py) reimplement Creality's closed CFS module and publish a
// `box` status object with ZERO key overlap with the stock schema: a flat
// `slots[]` array instead of the stock `T1`..`T4` nested unit objects. The
// stock parser produced 0 units on that payload, so the AMS panel rendered
// empty on a fully populated 4-bay CFS (v0.99.106).
//
// The payload below is the real box object from that bundle, verbatim apart
// from formatting. Sections of it are trimmed only where a subtree is
// irrelevant to the parse under test; nothing is invented.

#include "../helix_test_fixture.h"
#include "ams_backend_cfs.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/registered_backend.h"
#include "ui/ams_drawing_utils.h"

#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;
using namespace helix;

using json = nlohmann::json;

namespace {

/// The real flat `box` object from a debug bundle (K2 Plus, Jacob10383/kalico
/// v2026.08.00, box_count=4, four loaded bays + one external spool entry).
json make_flat_box_json() {
    return json::parse(R"({
        "data_ready": true,
        "driver_ready": true,
        "filament_detected": false,
        "filament_sensor_error": null,
        "api_version": 1,
        "humidity_pct": 22,
        "loaded_mask": 0,
        "loaded_slot": -1,
        "rfid_insert_reading_enabled": true,
        "rfid_startup_reading_enabled": false,
        "runout": null,
        "runout_swap_enabled": true,
        "slot_filament_mask": 15,
        "state": "IDLE",
        "state_code": 0,
        "status": "OK",
        "status_code": 0,
        "temp_c": 29,
        "tracking_active": false,
        "materials": {
            "ABS":    {"target_temp": 245},
            "ASA":    {"target_temp": 245},
            "PC":     {"target_temp": 270},
            "PET-CF": {"target_temp": 290},
            "PETG":   {"target_temp": 245},
            "PLA":    {"target_temp": 220},
            "PPS":    {"target_temp": 300}
        },
        "load_path": {
            "box_addr": null,
            "buffer": {"active": true, "state_code": 2, "status_code": 0},
            "encoder": {"active": false, "position_mm": null},
            "loaded_mask": 0,
            "loaded_slot": -1,
            "printhead_sensor": {"detected": false, "error": null},
            "slot_filament_mask": 15,
            "source_slot": null,
            "tracking_active": false
        },
        "slots": [
            {"brand": "Xplorer",   "color": "#111111", "external": false, "index": 0,
             "loaded": false, "material": "PPS",    "name": "2026_PPS",
             "present": true, "rfid_percent": null, "rfid_reserve": "", "spoolman_id": null},
            {"brand": "Polymaker", "color": "#F2F2F2", "external": false, "index": 1,
             "loaded": false, "material": "PC",     "name": "2026_PC",
             "present": true, "rfid_percent": null, "rfid_reserve": "", "spoolman_id": null},
            {"brand": "Jayo",      "color": "#111111", "external": false, "index": 2,
             "loaded": false, "material": "PETG",   "name": "2026_PETG",
             "present": true, "rfid_percent": null, "rfid_reserve": "", "spoolman_id": null},
            {"brand": "None",      "color": "#111111", "external": false, "index": 3,
             "loaded": false, "material": "PET-CF", "name": "2026_PET-CF",
             "present": true, "rfid_percent": null, "rfid_reserve": "", "spoolman_id": null},
            {"brand": "",          "color": "",        "external": true,  "index": 4,
             "loaded": false, "material": "",       "name": "",
             "present": true, "rfid_percent": null, "rfid_reserve": "", "spoolman_id": null}
        ]
    })");
}
} // namespace

// Runout signal
//
// filament_detected is the box gate's own presence boolean, the flat analogue
// of stock's filament_useup. `runout` is NOT that signal: it is the
// runout-SWAP PLAN — an ordered `chain` of fallback slots and the loaded_slot
// they back — which the module publishes whenever runout_swap_enabled is on
// and a lane is loaded, a healthy printing box included. Reading the plan's
// presence as an event fires a runout on the load-completion frame of a wholly
// successful load, and the episode that arms drops the loaded lane's
// remembered Spoolman link the moment the bay next reads empty.

TEST_CASE("CFS flat schema: runout comes from the gate, not the swap plan", "[ams][cfs][flat]") {
    struct Row {
        const char* name;
        const char* patch;
        bool runout;
    };
    // The plan is the live shape from a K2 Plus: slot 0 feeding, slot 1 backing it.
    for (const Row& row : {
             Row{"a healthy printing box publishing a swap plan",
                 R"([{"op": "replace", "path": "/filament_detected", "value": true},
                     {"op": "replace", "path": "/loaded_slot", "value": 0},
                     {"op": "replace", "path": "/slots/0/loaded", "value": true},
                     {"op": "replace", "path": "/runout",
                      "value": {"chain": [1], "loaded_slot": 0}}])",
                 false},
             Row{"an empty gate with no plan", "[]", true},
             // Klipper publishes a sensor field as null until its first read.
             Row{"a null gate reading",
                 R"([{"op": "replace", "path": "/filament_detected", "value": null},
                     {"op": "replace", "path": "/runout",
                      "value": {"chain": [1], "loaded_slot": 0}}])",
                 false},
             Row{"an absent gate reading",
                 R"([{"op": "remove", "path": "/filament_detected"},
                     {"op": "replace", "path": "/runout",
                      "value": {"chain": [1], "loaded_slot": 0}}])",
                 false},
         }) {
        INFO(row.name);
        const json box = make_flat_box_json().patch(json::parse(row.patch));
        const auto info = AmsBackendCfs::parse_box_status(box);
        CHECK(info.filament_runout == row.runout);
        if (box.value("loaded_slot", -1) == 0) {
            CHECK(info.units[0].slots[0].status == SlotStatus::LOADED);
        }
    }
}

// Robustness
//
// Same discipline as the stock parser: a null or wrong-typed field must
// degrade to a sentinel, never throw out of parse_box_status and drop the
// whole frame (see the safe_string/safe_int rationale in ams_backend_cfs.cpp).

TEST_CASE("CFS flat schema: malformed payloads degrade, never throw", "[ams][cfs][flat]") {
    struct Row {
        const char* name;
        const char* patch;
        int total_slots;
        const char* first_material;
        uint32_t first_color;
        bool sensors; // load_path gave the unit its encoder and buffer
    };
    for (const Row& row : {
             Row{"empty slots array", R"([{"op": "replace", "path": "/slots", "value": []}])", 0,
                 "", 0, false},
             Row{"null scalars",
                 R"([{"op": "replace", "path": "/temp_c", "value": null},
                     {"op": "replace", "path": "/humidity_pct", "value": null},
                     {"op": "replace", "path": "/loaded_slot", "value": null}])",
                 4, "PPS", 0x111111, true},
             Row{"wrong-typed slot fields",
                 R"([{"op": "replace", "path": "/slots/0/material", "value": 42},
                     {"op": "replace", "path": "/slots/0/color", "value": null},
                     {"op": "replace", "path": "/slots/0/brand", "value": []},
                     {"op": "replace", "path": "/slots/0/present", "value": "yes"}])",
                 4, "", kAmsDefaultSlotColor, true},
             Row{"a slot entry that is no object",
                 R"([{"op": "replace", "path": "/slots/1", "value": "-1"}])", 4, "PPS", 0x111111,
                 true},
             Row{"no load_path", R"([{"op": "remove", "path": "/load_path"}])", 4, "PPS", 0x111111,
                 false},
             Row{"a color that is no color",
                 R"([{"op": "replace", "path": "/slots/0/color", "value": "not-a-color"}])", 4,
                 "PPS", kAmsDefaultSlotColor, true},
         }) {
        INFO(row.name);
        const json box = make_flat_box_json().patch(json::parse(row.patch));
        const auto info = AmsBackendCfs::parse_box_status(box);
        REQUIRE(info.total_slots == row.total_slots);
        if (row.total_slots == 0) {
            continue;
        }
        const auto& unit = info.units[0];
        CHECK(unit.slots[0].material == row.first_material);
        CHECK(unit.slots[0].color_rgb == row.first_color);
        CHECK(unit.has_encoder == row.sensors);
        CHECK(unit.buffer_health.has_value() == row.sensors);
        // A skipped entry leaves its bay empty and the later ones in place.
        CHECK((unit.slots[1].status == SlotStatus::EMPTY) == box["slots"][1].is_string());
        CHECK(unit.slots[3].material == "PET-CF");
    }
}

// Fork macro dialect
//
// Signatures taken from the module itself (box.py `_register_commands` /
// `cmd_load` / `cmd_unload` / `_register_t_commands`), not inferred:
//
//   BOX_LOAD    SLOT=<n>            gcmd.get_int("SLOT", 0, minval=0, maxval=15)
//   BOX_UNLOAD  [MANUAL=0|1]        explicitly REJECTS SLOT
//   T<n>        [FLUSH=0|1]         tool change; default FLUSH=1
//
// There is NO BOX_CHANGE. The module owns the whole feed/purge/park sequence,
// so none of these carry the stock envelope.

TEST_CASE("CFS Fork dialect: gcode builders", "[ams][cfs][flat][fork]") {
    SECTION("load emits the Box-owned T command") {
        REQUIRE(AmsBackendCfs::load_gcode(0, CfsMacroVariant::Fork) == "T0");
        REQUIRE(AmsBackendCfs::load_gcode(7, CfsMacroVariant::Fork) == "T7");
        REQUIRE(AmsBackendCfs::load_gcode(15, CfsMacroVariant::Fork) == "T15");
    }

    SECTION("unload emits a bare BOX_UNLOAD — never with SLOT") {
        // box.py raises "BOX_UNLOAD no longer accepts SLOT".
        REQUIRE(AmsBackendCfs::unload_gcode(CfsMacroVariant::Fork) == "BOX_UNLOAD");
    }

    SECTION("swap emits the T<n> toolchange, not BOX_CHANGE") {
        REQUIRE(AmsBackendCfs::swap_gcode(0, CfsMacroVariant::Fork) == "T0");
        REQUIRE(AmsBackendCfs::swap_gcode(3, CfsMacroVariant::Fork) == "T3");
    }

    SECTION("out-of-range slot yields no command") {
        REQUIRE(AmsBackendCfs::load_gcode(-1, CfsMacroVariant::Fork).empty());
        REQUIRE(AmsBackendCfs::load_gcode(16, CfsMacroVariant::Fork).empty());
        REQUIRE(AmsBackendCfs::swap_gcode(-1, CfsMacroVariant::Fork).empty());
        REQUIRE(AmsBackendCfs::swap_gcode(16, CfsMacroVariant::Fork).empty());
    }

    SECTION("stock dialects are untouched by the Fork addition") {
        REQUIRE(AmsBackendCfs::load_gcode(1, CfsMacroVariant::K2).find("CR_BOX_EXTRUDE") !=
                std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(1, CfsMacroVariant::K1).find("BOX_EXTRUDE_MATERIAL") !=
                std::string::npos);
        REQUIRE(AmsBackendCfs::unload_gcode(CfsMacroVariant::K2).find("CR_BOX_RETRUDE") !=
                std::string::npos);
    }
}

// Fork slot metadata write

TEST_CASE("CFS Fork dialect: slot metadata write", "[ams][cfs][flat][fork]") {
    // _BOX_SLOT_SET SLOT=<n> MATERIAL="<str>" COLOR="#RRGGBB" BRAND="..." NAME="..."
    // All three of SLOT/MATERIAL/COLOR are REQUIRED — box.py raises on any
    // missing one, so a color-only write (the stock BOX_MODIFY_TN_DATA shape)
    // is not expressible and must carry the material along.
    SECTION("emits the full Box profile with quoted values") {
        const std::string g =
            AmsBackendCfs::slot_set_gcode(2, "PETG", 0x0A2989, "eSUN", "Ocean Blue", 42);
        REQUIRE(g == "_BOX_SLOT_SET SLOT=2 MATERIAL=\"PETG\" COLOR=\"#0A2989\" BRAND=\"eSUN\" "
                     "NAME=\"Ocean Blue\" SPOOLMAN_ID=42");
    }

    SECTION("clears optional Box profile fields") {
        REQUIRE(AmsBackendCfs::slot_set_gcode(0, "PLA", 0x000000, "", "", 0) ==
                "_BOX_SLOT_SET SLOT=0 MATERIAL=\"PLA\" COLOR=\"#000000\" BRAND=\"\" NAME=\"\" "
                "SPOOLMAN_ID=-1");
    }

    SECTION("a brand or name Klipper would cut short or unquote goes out empty") {
        for (const char* text : {"Red #1", "PLA;M112", "x*y", "A\\B", "Bob \"Blue\"", "a\nb"}) {
            INFO(text);
            CHECK(AmsBackendCfs::slot_set_gcode(0, "petg", 0xFFFFFF, text, "Ocean Blue", 7) ==
                  "_BOX_SLOT_SET SLOT=0 MATERIAL=\"PETG\" COLOR=\"#FFFFFF\" BRAND=\"\" "
                  "NAME=\"Ocean Blue\" SPOOLMAN_ID=7");
            CHECK(AmsBackendCfs::slot_set_gcode(0, "petg", 0xFFFFFF, "eSUN", text, 7) ==
                  "_BOX_SLOT_SET SLOT=0 MATERIAL=\"PETG\" COLOR=\"#FFFFFF\" BRAND=\"eSUN\" "
                  "NAME=\"\" SPOOLMAN_ID=7");
        }
    }

    SECTION("no command for a material outside the G-code-safe set") {
        for (const char* material : {"PLA #2", "PLA;M112", "PLA*3", "say \"hi\""}) {
            INFO(material);
            CHECK(AmsBackendCfs::slot_set_gcode(0, material, 0xFFFFFF, "", "", 0).empty());
        }
    }

    SECTION("quotes free-text material names") {
        REQUIRE(AmsBackendCfs::slot_set_gcode(0, "PLA Matte", 0xFFFFFF, "", "", 0) ==
                "_BOX_SLOT_SET SLOT=0 MATERIAL=\"PLA MATTE\" COLOR=\"#FFFFFF\" BRAND=\"\" "
                "NAME=\"\" SPOOLMAN_ID=-1");
    }

    SECTION("no command without a material — the module would reject it") {
        REQUIRE(AmsBackendCfs::slot_set_gcode(0, "", 0xFFFFFF, "", "", 0).empty());
    }

    SECTION("out-of-range slot yields no command") {
        REQUIRE(AmsBackendCfs::slot_set_gcode(-1, "PLA", 0xFFFFFF, "", "", 0).empty());
        REQUIRE(AmsBackendCfs::slot_set_gcode(16, "PLA", 0xFFFFFF, "", "", 0).empty());
    }
}

// Real four-box payload (K2 Plus, box_count 4)

namespace {

json load_box_fixture(const std::string& name) {
    const std::string src = __FILE__;
    const auto pos = src.rfind("tests/unit/");
    const std::string dir =
        (pos == std::string::npos ? std::string() : src.substr(0, pos)) + "tests/fixtures/";
    std::ifstream f(dir + name);
    INFO("fixture missing or unreadable: " << dir + name);
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return j;
}

std::vector<int> units_with_environment(const AmsSystemInfo& info) {
    std::vector<int> out;
    for (const auto& u : info.units) {
        if (u.environment.has_value()) {
            out.push_back(u.unit_index);
        }
    }
    return out;
}

} // namespace

// loaded_slot indexes the payload's slots[], which includes the external entry
// no unit lists: a bay maps straight through, the external holder to the -2
// bypass sentinel. The holder's index is read from the payload, so it moves with
// the box count.
TEST_CASE("CFS flat schema: loaded_slot vs the external entry", "[ams][cfs][flat]") {
    const json one_box = make_flat_box_json();
    const json four_box = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    struct Row {
        const json* box;
        int loaded_slot;
        int current_slot;
    };
    for (const Row& row : {Row{&one_box, 2, 2}, Row{&one_box, 4, -2}, Row{&one_box, -1, -1},
                           Row{&one_box, 99, -1}, Row{&four_box, 16, -2}}) {
        CAPTURE(row.loaded_slot);
        json box = *row.box;
        box["loaded_slot"] = row.loaded_slot;
        const auto info = AmsBackendCfs::parse_box_status(box);
        CHECK(info.current_slot == row.current_slot);
        if (row.current_slot != -1) {
            CHECK(info.current_tool == row.current_slot);
        }
    }
}

// The payload's one temp/humidity reading belongs to the box load_path.box_addr
// names (1-based), not to whichever box parses first.
TEST_CASE("CFS flat: the environment reading lands on the box load_path.box_addr names",
          "[ams][cfs][flat][fork][environment]") {
    auto box = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    struct Row {
        json box_addr;
        int unit;
    };
    // Null, or an address naming no listed box, keeps it on the first unit.
    for (const Row& row : {Row{4, 3}, Row{2, 1}, Row{nullptr, 0}, Row{9, 0}, Row{0, 0}}) {
        CAPTURE(row.box_addr.dump());
        box["load_path"]["box_addr"] = row.box_addr;
        const auto info = AmsBackendCfs::parse_box_status(box);
        REQUIRE(units_with_environment(info) == std::vector<int>{row.unit});
        CHECK(info.units[row.unit].environment->temperature_c == 27.0f);
        CHECK(info.units[row.unit].environment->humidity_pct == 54.0f);
    }
}

// Stock frames merged as deltas (a unit joining, the active lane letter, the
// toolhead switch, a runout latch, a bay insert, a unit going off the bus), the
// extruder and motor objects, then a flat fork frame.

namespace {

class CapturingCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;

    std::vector<std::string> captured;

    AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return AmsErrorHelper::success();
    }
};

struct CfsGoldenFixture : public HelixTestFixture {
    CfsGoldenFixture() {
        CfsTestAccess::answer_unit_registration(backend, json::object());
    }

    ~CfsGoldenFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// @p captured then holds what this frame alone dispatched.
    void feed(const json& params) {
        backend.captured.clear();
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend.fire_status(notification);
        helix::ui::UpdateQueue::instance().drain();
    }

    helix::test::RegisteredWired<CapturingCfs> backend_reg;
    helix::test::WiredBackend<CapturingCfs>& backend = *backend_reg;
};

json golden_unit(const std::string& letter, std::vector<std::string> vendors) {
    return json{{"state", "connect"},
                {"temperature", "27"},
                {"dry_and_humidity", "48"},
                {"filament", letter},
                {"version", "1.1.3"},
                {"sn", "GOLDEN"},
                {"vender", vendors},
                {"remain_len", json::array({"35", "57", "-1", "-1"})},
                {"color_value", json::array({"0FF0000", "000FF00", "0000000", "0000000"})},
                {"material_type", json::array({"101001", "101001", "-1", "-1"})},
                {"change_color_num", json::array({"-1", "-1", "-1", "-1"})}};
}

} // namespace

TEST_CASE_METHOD(CfsGoldenFixture, "CFS golden status sequence",
                 "[ams][cfs][golden][tool_layout][ams_draw]") {
    const auto info = [this] { return backend.get_system_info(); };
    const auto first_status = [&info] { return info().units[0].slots[0].status; };
    const auto switch_reads = [this](const json& detected) {
        feed(json{{"filament_switch_sensor filament_sensor", {{"filament_detected", detected}}}});
    };

    feed(json{{"box",
               {{"state", "connect"},
                {"filament", 1},
                {"auto_refill", 1},
                {"enable", 1},
                {"filament_useup", 0},
                {"map", {{"T1A", "T1A"}, {"T1B", "T1B"}}},
                {"T1", golden_unit("None", {"Creality", "Creality", "none", "none"})}}}});
    REQUIRE(info().units.size() == 1);
    CHECK(info().units[0].name == "T1");
    CHECK(info().total_slots == 4);
    REQUIRE(info().units[0].environment.has_value());
    CHECK(info().units[0].environment->temperature_c == 27.0f);
    CHECK(info().units[0].environment->humidity_pct == 48.0f);
    CHECK(info().units[0].slots[0].color_rgb == 0xFF0000);
    CHECK(info().units[0].slots[1].color_rgb == 0x00FF00);
    CHECK(info().endless_spool_enabled);

    feed(json{{"box", {{"T2", golden_unit("None", {"Creality", "none", "none", "none"})}}}});
    CHECK(info().units.size() == 2);
    CHECK(info().total_slots == 8);

    feed(json{{"box", {{"T1", {{"filament", "A"}}}}}});
    CHECK(info().current_slot == 0);
    CHECK_FALSE(info().filament_loaded);

    switch_reads(true);
    CHECK(info().filament_loaded);
    CHECK(first_status() == SlotStatus::LOADED);
    switch_reads(nullptr);
    CHECK(info().filament_loaded);
    feed(json{{"extruder", {{"target", 220.0}, {"temperature", 215.5}}}});
    feed(json{{"motor_control", {{"motor_ready", true}}}});

    feed(json{{"box", {{"filament", 1}, {"filament_useup", 1}}}});
    CHECK(info().filament_runout);
    feed(json{{"box", {{"T1", {{"vender", {"Creality", "Creality", "Creality", "none"}}}}}}});
    CHECK(info().units[0].slots[2].status == SlotStatus::AVAILABLE);
    feed(json{{"box", {{"filament", 1}, {"filament_useup", 0}}}});
    CHECK_FALSE(info().filament_runout);
    CHECK(backend.captured == std::vector<std::string>{"BOX_INFO_REFRESH ADDR=1 NUM=4"});

    feed(json{{"box", {{"T2", {{"state", "None"}}}}}});
    CHECK(info().units.size() == 1);
    CHECK(info().total_slots == 4);
    feed(json{{"box", {{"measuring_wheel", 3}}}});
    CHECK(info().current_slot == 0);

    switch_reads(false);
    CHECK_FALSE(info().filament_loaded);
    CHECK(first_status() == SlotStatus::AVAILABLE);

    feed(json{{"box", load_box_fixture("cfs_fork_four_box_L8MMBCCK.json")}});
    CHECK(info().total_slots == 16);
    CHECK(info().current_slot == -1);
    CHECK(info().filament_runout);
    CHECK(CfsTestAccess::macro_variant(backend) == CfsMacroVariant::Fork);
    // Four boxes converge on one toolhead.
    const auto layout = ams_draw::compute_system_tool_layout(info(), nullptr);
    CHECK(layout.total_physical_tools == 1);
    REQUIRE(layout.units.size() == 4);
    for (const auto& unit : layout.units) {
        CHECK(unit.tool_count == 1);
        CHECK(unit.first_physical_tool == 0);
    }
    switch_reads(true);
    CHECK(info().filament_loaded);
}

// Flat frames are deltas. Klipper sends a status object's changed top-level
// fields only, each one whole, so a frame that edits a slot carries `slots`
// and nothing else. The backend reads the box as the sum of every frame
// since the session began (Jacob10383/k2-plus-custom-firmware#3).

namespace {

/// The frame Klipper sends when a status object goes from @p before to
/// @p after: every top-level field whose value changed, carried whole.
json klipper_delta(const json& before, const json& after) {
    json out = json::object();
    for (const auto& [key, value] : after.items()) {
        if (!before.contains(key) || before[key] != value) {
            out[key] = value;
        }
    }
    return out;
}

json box_frame(const json& box) {
    return json{{"box", box}};
}

} // namespace

TEST_CASE_METHOD(CfsGoldenFixture, "CFS Fork dialect: a runout offers no box reset the fork lacks",
                 "[ams][cfs][flat][fork]") {
    feed(box_frame(make_flat_box_json()));
    helix::ClassifyContext paused;
    paused.is_paused = true;
    const auto ev = backend.classify_error("// no identical supplies", paused);
    REQUIRE(ev.has_value());
    REQUIRE(ev->recovery_actions.size() == 1);
    CHECK(ev->recovery_actions[0].gcode == "RESUME");
}

TEST_CASE_METHOD(CfsGoldenFixture, "CFS flat: a runout-plan delta reads the bays it names",
                 "[ams][cfs][flat]") {
    const json full = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    feed(box_frame(full));
    REQUIRE(backend.get_endless_spool_config().empty());

    json planned = full;
    planned["runout"] = json{{"loaded_slot", 2}, {"chain", json::array({3})}};
    feed(box_frame(klipper_delta(full, planned)));

    CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 2) == 3);
}

TEST_CASE_METHOD(CfsGoldenFixture, "CFS flat: a new session forgets the last one's frames",
                 "[ams][cfs][flat][environment]") {
    const json full = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    feed(box_frame(full));
    REQUIRE(units_with_environment(backend.get_system_info()) == std::vector<int>{0});

    CfsTestAccess::start_load(backend);

    // The new session's box states its slots but no reading yet: the old
    // session's temp_c must not fill the gap.
    json no_reading = full;
    no_reading.erase("temp_c");
    no_reading.erase("humidity_pct");
    feed(box_frame(json{{"slots", no_reading["slots"]}}));

    const auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 4);
    CHECK(units_with_environment(info).empty());
}

TEST_CASE_METHOD(CfsGoldenFixture, "CFS flat: a delta field replaces its predecessor whole",
                 "[ams][cfs][flat]") {
    const json full = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    REQUIRE(full["materials"].contains("PLA"));
    feed(box_frame(full));
    const int stated = full["materials"]["PLA"]["target_temp"].get<int>();
    REQUIRE(backend.get_system_info().units[0].slots[0].nozzle_temp_max == stated);

    // A material deleted from box.py's table: Klipper sends the whole new
    // table, and the PLA entry it no longer lists is gone.
    json edited = full;
    edited["materials"].erase("PLA");
    feed(box_frame(klipper_delta(full, edited)));

    const auto info = backend.get_system_info();
    CHECK(info.units[0].slots[0].material == "PLA");
    CHECK(info.units[0].slots[0].nozzle_temp_max != stated);
}

namespace {

/// The four-box fixture with bay 2 threaded through to the toolhead.
json flat_box_with_bay_2_loaded() {
    json box = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    box["loaded_slot"] = 2;
    box["slots"][2]["loaded"] = true;
    return box;
}

} // namespace

TEST_CASE_METHOD(CfsGoldenFixture,
                 "CFS flat: a delta before the new session's first full frame changes nothing",
                 "[ams][cfs][flat]") {
    const json full = flat_box_with_bay_2_loaded();
    feed(box_frame(full));
    REQUIRE(backend.get_system_info().current_slot == 2);

    CfsTestAccess::start_load(backend);

    // A notify can beat the initial query's answer. It names no slots, so
    // there is no box to parse yet.
    feed(box_frame(json{{"temp_c", 31}}));
    auto info = backend.get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.units.size() == 4);

    // The query's full frame lands, and the delta's field is in the merge.
    json answered = full;
    answered.erase("temp_c");
    feed(box_frame(answered));
    info = backend.get_system_info();
    CHECK(info.current_slot == 2);
    REQUIRE(units_with_environment(info) == std::vector<int>{0});
    CHECK(info.units[0].environment->temperature_c == 31.0f);
}

TEST_CASE_METHOD(CfsGoldenFixture, "CFS: a stock unit frame after flat ones returns to stock",
                 "[ams][cfs][flat]") {
    json both = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    both["T1"] = golden_unit("None", {"Creality", "Creality", "none", "none"});
    CHECK(AmsBackendCfs::detect_schema(both) == CfsSchema::Flat);
    feed(box_frame(both));
    // The T{n} mirror changes by itself and names no stock unit.
    feed(box_frame(json{{"T1", both["T1"]}}));
    REQUIRE(CfsTestAccess::macro_variant(backend) == CfsMacroVariant::Fork);
    REQUIRE(backend.get_system_info().units.size() == 4);

    feed(box_frame(json{{"state", "connect"},
                        {"filament", 1},
                        {"auto_refill", 1},
                        {"filament_useup", 0},
                        {"map", json{{"T1A", "T1A"}, {"T1B", "T1B"}}},
                        {"T1", golden_unit("None", {"Creality", "Creality", "none", "none"})}}));
    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(CfsTestAccess::macro_variant(backend) != CfsMacroVariant::Fork);
    CHECK_FALSE(info.filament_runout);

    // Stock deltas that name no unit read as stock: the runout latch and the
    // tool map come from them, and the merged units survive.
    feed(box_frame(json{{"filament", 1}, {"filament_useup", 1}}));
    feed(box_frame(json{{"map", json{{"T1A", "T1B"}, {"T1B", "T1A"}}}}));
    info = backend.get_system_info();
    CHECK(info.filament_runout);
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].slots[0].brand == "Creality");
    REQUIRE(info.tool_to_slot_map.size() >= 2);
    CHECK(info.tool_to_slot_map[0] == 1);
    CHECK(info.tool_to_slot_map[1] == 0);
}

namespace {

/// The four-box fixture as revision 2 reports it: one reading per box in
/// boxes[], listed out of address order so a join by position would misfile
/// them. Box 2 is offline and box 4 is not listed.
json make_revision2_box() {
    json box = load_box_fixture("cfs_fork_four_box_L8MMBCCK.json");
    box["api_revision"] = 2;
    box["boxes"] = json::parse(R"([
        {"address": 3, "online": true, "slots": [8, 9, 10, 11],
         "temp_c": 30.5, "humidity_pct": 61, "fault": null},
        {"address": 1, "online": true, "slots": [0, 1, 2, 3],
         "temp_c": 24, "humidity_pct": 38, "fault": null},
        {"address": 2, "online": false, "slots": [4, 5, 6, 7],
         "temp_c": null, "humidity_pct": null, "fault": null}
    ])");
    return box;
}

} // namespace

TEST_CASE("CFS flat: revision 2 gives each box its own environment reading",
          "[ams][cfs][flat][fork][environment][boxes]") {
    const json box = make_revision2_box();
    const auto reported = AmsBackendCfs::parse_box_status(box);
    REQUIRE(reported.units.size() == 4);
    REQUIRE(units_with_environment(reported) == std::vector<int>{0, 2});
    CHECK(reported.units[0].environment->temperature_c == 24.0f);
    CHECK(reported.units[0].environment->humidity_pct == 38.0f);
    CHECK(reported.units[0].environment->has_humidity);
    CHECK(reported.units[2].environment->temperature_c == 30.5f);
    CHECK(reported.units[2].environment->humidity_pct == 61.0f);

    struct Row {
        const char* name;
        const char* patch;
        std::vector<int> units;
    };
    for (const Row& row : {
             Row{"an online box with null readings",
                 R"([{"op": "replace", "path": "/boxes/0/temp_c", "value": null},
                     {"op": "replace", "path": "/boxes/0/humidity_pct", "value": null}])",
                 {0}},
             Row{"an offline box with a stale reading",
                 R"([{"op": "replace", "path": "/boxes/2/temp_c", "value": 22},
                     {"op": "replace", "path": "/boxes/2/humidity_pct", "value": 40}])",
                 {0, 2}},
             Row{"the top-level pair is not also attributed",
                 R"([{"op": "replace", "path": "/load_path/box_addr", "value": 4}])",
                 {0, 2}},
             Row{"boxes empty before the first poll",
                 R"([{"op": "replace", "path": "/boxes", "value": []}])",
                 {}},
         }) {
        INFO(row.name);
        CHECK(units_with_environment(
                  AmsBackendCfs::parse_box_status(box.patch(json::parse(row.patch)))) == row.units);
    }

    // Revision 1 ignores boxes[] and attributes the top-level pair.
    json rev1 = box;
    rev1.erase("api_revision");
    rev1["load_path"]["box_addr"] = 2;
    const auto info = AmsBackendCfs::parse_box_status(rev1);
    REQUIRE(units_with_environment(info) == std::vector<int>{1});
    CHECK(info.units[1].environment->temperature_c == 27.0f);
    CHECK(info.units[1].environment->humidity_pct == 54.0f);
}

TEST_CASE_METHOD(CfsGoldenFixture,
                 "CFS flat: a box reporting offline reads disconnected until it returns",
                 "[ams][cfs][flat][boxes]") {
    const json full = make_revision2_box();
    feed(box_frame(full));
    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 4);
    CHECK(info.units[0].connected);
    CHECK_FALSE(info.units[1].connected);
    CHECK(info.units[2].connected);
    // Not listed in boxes[]: nothing says it is offline.
    CHECK(info.units[3].connected);

    json back = full;
    back["boxes"][2]["online"] = true;
    back["boxes"][2]["temp_c"] = 23;
    back["boxes"][2]["humidity_pct"] = 41;
    feed(box_frame(klipper_delta(full, back)));
    info = backend.get_system_info();
    CHECK(info.units[1].connected);
    REQUIRE(units_with_environment(info) == std::vector<int>{0, 1, 2});

    feed(box_frame(klipper_delta(back, full)));
    info = backend.get_system_info();
    CHECK_FALSE(info.units[1].connected);
    CHECK(info.units[0].connected);
}
