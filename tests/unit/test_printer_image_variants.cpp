// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_image_variants.cpp
 * @brief The image_variants matcher: which database image a detected printer shows
 */

#include "printer_image_variants.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsType;
using helix::printer_images::HardwareFacts;
using helix::printer_images::is_known_variant_condition;
using helix::printer_images::is_valid_variant_condition_value;
using helix::printer_images::select_image;
using helix::printer_images::variant_matches;
using nlohmann::json;

namespace {

const HardwareFacts kNoHardware{};
const HardwareFacts kCfs{{AmsType::CFS}};
const HardwareFacts kTopFitted{{}, true};
const HardwareFacts kChamberHeater{{}, false, true};

} // namespace

TEST_CASE("select_image picks the picture for the detected hardware", "[printer_image_variants]") {
    const json afc_then_cfs = json::array({
        {{"when", {{"filament_system", "afc"}}}, {"image", "with-afc.png"}},
        {{"when", {{"filament_system", "cfs"}}}},
        {{"when", {{"filament_system", "cfs"}}}, {"image", "first-cfs.png"}},
        {{"when", {{"filament_system", "cfs"}}}, {"image", "second-cfs.png"}},
    });
    const json unknown_key = json::array({{{"when", {{"unit_count", 2}}}, {"image", "two.png"}}});
    const json top_or_heater = json::array({
        {{"when", {{"enclosure_top", true}}}, {"image", "with-top.png"}},
        {{"when", {{"chamber_heater", true}}}, {"image", "with-top.png"}},
    });
    struct Row {
        const char* what;
        json variants;
        HardwareFacts hardware;
        const char* image;
    };
    const Row rows[] = {
        {"no variants", nullptr, kCfs, "plain.png"},
        {"first match with an image wins", afc_then_cfs, kCfs, "first-cfs.png"},
        {"any detected backend counts", afc_then_cfs,
         HardwareFacts{{AmsType::HAPPY_HARE, AmsType::CFS}}, "first-cfs.png"},
        {"no match", afc_then_cfs, kNoHardware, "plain.png"},
        {"a condition this build cannot evaluate", unknown_key, kCfs, "plain.png"},
        {"fitted top", top_or_heater, kTopFitted, "with-top.png"},
        {"chamber heater", top_or_heater, kChamberHeater, "with-top.png"},
        {"both", top_or_heater, HardwareFacts{{}, true, true}, "with-top.png"},
        {"neither", top_or_heater, kNoHardware, "plain.png"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        json entry{{"image", "plain.png"}};
        if (!row.variants.is_null()) {
            entry["image_variants"] = row.variants;
        }
        CHECK(select_image(entry, row.hardware) == row.image);
    }
    CHECK(select_image(json::object(), kCfs).empty());
}

TEST_CASE("variant_matches needs every condition, well formed", "[printer_image_variants]") {
    const json cfs_and_top{{"filament_system", "cfs"}, {"enclosure_top", true}};
    struct Row {
        json when;
        HardwareFacts hardware;
        bool matches;
    };
    const Row rows[] = {
        {json::object(), kNoHardware, true},
        {{{"enclosure", true}}, kCfs, false},
        {{{"filament_system", "cfs"}, {"unit_count", 2}}, kCfs, false},
        {"cfs", kCfs, false},
        {json::array(), kCfs, false},
        {{{"filament_system", 6}}, kCfs, false},
        {{{"filament_system", "not-a-system"}}, kNoHardware, false},
        // "none" names no filament system, so it cannot match a bare printer.
        {{{"filament_system", "none"}}, kNoHardware, false},
        // A tool changer is a kind of toolhead, not a filament system.
        {{{"filament_system", "tool_changer"}}, HardwareFacts{{AmsType::TOOL_CHANGER}}, false},
        // false names the bare printer, which includes one that reports no top or heater.
        {{{"enclosure_top", false}}, kNoHardware, true},
        {{{"enclosure_top", false}}, kTopFitted, false},
        {{{"chamber_heater", false}}, kNoHardware, true},
        {{{"chamber_heater", false}}, kChamberHeater, false},
        {cfs_and_top, HardwareFacts{{AmsType::CFS}, true}, true},
        {cfs_and_top, kCfs, false},
        {cfs_and_top, kTopFitted, false},
        {{{"enclosure_top", 1}}, kTopFitted, false},
        {{{"enclosure_top", "true"}}, kTopFitted, false},
        {{{"enclosure_top", nullptr}}, kNoHardware, false},
        {{{"enclosure_top", 0}}, kNoHardware, false},
        {{{"chamber_heater", 1}}, kChamberHeater, false},
        {{{"chamber_heater", nullptr}}, kNoHardware, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.when.dump());
        CHECK(variant_matches(row.when, row.hardware) == row.matches);
    }
}

TEST_CASE("variant condition vocabulary", "[printer_image_variants]") {
    struct Row {
        const char* key;
        json value;
        bool known, valid;
    };
    const Row rows[] = {
        {"filament_system", "cfs", true, true},   {"filament_system", "happy_hare", true, true},
        {"filament_system", "none", true, false}, {"filament_system", "tool_changer", true, false},
        {"filament_system", 6, true, false},      {"enclosure", true, false, false},
        {"enclosure_top", true, true, true},      {"enclosure_top", false, true, true},
        {"enclosure_top", 1, true, false},        {"enclosure_top", "true", true, false},
        {"chamber_heater", true, true, true},     {"chamber_heater", false, true, true},
        {"chamber_heater", 1, true, false},       {"chamber_heater", "true", true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.key, row.value.dump());
        CHECK(is_known_variant_condition(row.key) == row.known);
        CHECK(is_valid_variant_condition_value(row.key, row.value) == row.valid);
    }
}
