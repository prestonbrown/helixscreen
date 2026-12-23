// SPDX-License-Identifier: GPL-3.0-or-later
#include "firmware_fault_codes.h"
#include "printer_discovery.h"
#include "qidi_fault_codes.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// A printer with a QIDI Box, as discovery sees it.
PrinterDiscovery qidi_box_printer() {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"box_extras", "box_stepper slot0", "box_stepper slot1",
                                            "box_stepper slot2", "box_stepper slot3",
                                            "save_variables", "extruder", "heater_bed"}));
    return hw;
}

} // namespace

TEST_CASE("a QIDI runout leaves the paused print to the runout dialog", "[qidi][fault-codes]") {
    // The runout guidance (Load, Resume) owns a paused runout; this code says
    // why beside it, and stands down where that dialog explains its slot.
    ClassifyContext paused;
    paused.is_paused = true;
    const auto e = qidi::classify_fault_line(
        "// Code:QDE_004_016; Message:The filament has been exhausted, please load the filament "
        "to 1B.",
        paused);
    REQUIRE(e.has_value());
    CHECK(e->severity == ErrorSeverity::WARNING);
    CHECK(e->runout_lane == 1);
    CHECK(e->title.find("Slot 2") != std::string::npos);
}

TEST_CASE("a QIDI code without a row keeps the firmware's message", "[qidi][fault-codes]") {
    ClassifyContext idle;
    const auto e =
        qidi::classify_fault_line("Code:QDE_004_008; Message:Extruder unloading failure.", idle);
    REQUIRE(e.has_value());
    CHECK(e->title.empty());
    CHECK(e->detail == "Extruder unloading failure.");
}

TEST_CASE("retry_step names a fault and its slot", "[qidi][fault-codes]") {
    int slot = -1;
    const auto c = qidi::decode_retry_step("QDE_004_006_3", &slot);
    REQUIRE(c.has_value());
    CHECK(c->index == 6);
    CHECK(slot == 3);
    CHECK(qidi::try_again_retries(*c));

    const auto global = qidi::decode_retry_step("QDE_004_016_00", &slot);
    REQUIRE(global.has_value());
    CHECK(slot == 0);
    CHECK_FALSE(qidi::try_again_retries(*global));

    CHECK_FALSE(qidi::decode_retry_step("None", &slot).has_value());
    CHECK_FALSE(qidi::decode_retry_step("", &slot).has_value());
}

TEST_CASE("a QIDI printer's comment lines classify only when they carry a code",
          "[qidi][fault-codes]") {
    const PrinterDiscovery hw = qidi_box_printer();
    REQUIRE(faultcodes::firmware_reports_fault_codes(hw));
    ClassifyContext printing;
    printing.is_printing = true;

    const auto coded = faultcodes::classify(
        hw, "// Code:QDE_004_005; Message:Please load the filament to 3A first.", printing);
    REQUIRE(coded.has_value());
    CHECK(coded->code == "QDE_004_005");
    CHECK(coded->severity == ErrorSeverity::CRITICAL);

    // The unprefixed channel the chamber fan raises on.
    const auto bare = faultcodes::classify(
        hw,
        "Code:QDE_002_002;Message:{\"fan_name\":\"chamber_fan\"} speed check error ,turn off "
        "{\"heater\":\"[chamber]\"}",
        printing);
    REQUIRE(bare.has_value());
    CHECK(bare->code == "QDE_002_002");

    CHECK_FALSE(faultcodes::classify(hw, "// Print already paused", printing).has_value());
    CHECK_FALSE(faultcodes::classify(hw, "ok", printing).has_value());
}
