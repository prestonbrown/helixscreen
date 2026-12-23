// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ace_slot_parse.h"
#include "ace_status_parse.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::ace;

TEST_CASE("ACE status parse reads a slot entry", "[ace][status_parse]") {
    const SlotDelta s = read_slot(json{{"status", "ready"},
                                       {"color", json::array({255, 85, 0})},
                                       {"material", "PETG"},
                                       {"type", "PLA"},
                                       {"tool", 5},
                                       {"rfid", 2},
                                       {"park_state", "parked"},
                                       {"temp_min", "190"},
                                       {"temp_max", 230}});
    CHECK(s.status_word == "ready");
    CHECK(s.status == SlotStatus::AVAILABLE);
    CHECK(s.color == 0xFF5500u);
    CHECK(s.material == "PETG");
    CHECK(s.tool == 5);
    CHECK(s.tag_read == TagRead::Identified);
    CHECK(s.park_state == ParkState::Parked);
    CHECK(s.temp_min == 190);
    CHECK(s.temp_max == 230);

    const SlotDelta bare = read_slot(json{{"type", "ABS"}, {"park_state", "loaded"}});
    CHECK_FALSE(bare.status);
    CHECK_FALSE(bare.color);
    CHECK(bare.material == "ABS");
    CHECK(bare.tool == -1);
    CHECK(bare.tag_read == TagRead::Silent);
    CHECK(bare.park_state == ParkState::Loaded);
    CHECK_FALSE(bare.temp_min);

    CHECK(read_slot(json{{"park_state", "staged"}}).park_state == ParkState::Unknown);
    CHECK_FALSE(read_slot(json{{"temp_min", "hot"}}).temp_min);
}

TEST_CASE("ACE status parse names the first slot stating loaded", "[ace][status_parse]") {
    const ObjectDelta d = parse_ace_object(
        json{{"slots", json::array({json{{"status", "ready"}}, 3, json{{"status", "loaded"}},
                                    json{{"status", "loaded"}}})}});
    CHECK(d.first_loaded_entry == 2);
    CHECK_FALSE(parse_ace_object(json{{"slots", json::array({json{{"status", "ready"}}})}})
                    .first_loaded_entry);
}

TEST_CASE("ACE status parse reads the slot native current_filament names", "[ace][status_parse]") {
    const auto slot = [](const char* cf) {
        return parse_ace_object(json{{"current_filament", cf}}).current_filament_slot;
    };
    CHECK(slot("0-2") == 2);
    CHECK(slot("1-0") == 0);
    CHECK_FALSE(slot(""));
    CHECK_FALSE(slot("2"));
    CHECK_FALSE(slot("0-"));
    CHECK_FALSE(slot("0-x"));
    CHECK_FALSE(slot("0--1"));
}

TEST_CASE("yield_to_record clears only the fields the record states", "[ace][slot_parse]") {
    ams::Observation hub(ams::ObservationSource::Firmware);
    hub.color_rgb = 0x112233u;
    hub.material = "PLA";
    hub.brand = "Acme";

    ams::Observation record(ams::ObservationSource::Record);
    record.material = "PETG";
    std::optional<ams::Observation> rec = record;
    yield_to_record(hub, rec);
    CHECK(hub.color_rgb.has_value());
    CHECK_FALSE(hub.material.has_value());
    CHECK(hub.brand.has_value());

    yield_to_record(hub, std::nullopt);
    CHECK(hub.color_rgb.has_value());
    CHECK(hub.brand.has_value());
}
