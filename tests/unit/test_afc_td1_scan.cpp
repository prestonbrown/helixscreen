// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AFC TD-1 scanner readings (td1_color / td1_td / td1_scan_time on a lane object)
// land in the slot's generic scan fields (#1151).

#include "ams_backend_afc.h"
#include "ams_types.h"
#include "test_helpers/afc_test_access.h"

#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

class Td1Helper : public AmsBackendAfc {
  public:
    Td1Helper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2"};
        AfcTestAccess::initialize_slots(*this, names);
    }
    void feed_lane(const json& data) {
        json params;
        params["AFC_stepper lane1"] = data;
        json notification;
        notification["params"] = json::array({params, 0.0});
        handle_status_update(notification);
    }
};

} // namespace

TEST_CASE("TD-1 lane scan populates the generic slot scan fields", "[ams][afc][td1]") {
    Td1Helper afc;
    afc.feed_lane({{"material", "PLA"},
                   {"color", "#112233"},
                   {"td1_color", "FF8800"},
                   {"td1_td", 1.7},
                   {"td1_scan_time", "2026-10-08T09:30:00"}});

    const SlotInfo slot = afc.get_slot_info(0);
    REQUIRE(slot.has_scan());
    CHECK(*slot.scanned_color_rgb == 0xFF8800);
    CHECK(slot.scanned_td == Catch::Approx(1.7f));
    CHECK(slot.scanned_time == "2026-10-08T09:30:00");
    // The scan is a hint: the lane's own colour is untouched.
    CHECK(slot.color_rgb == 0x112233);
}

TEST_CASE("TD-1 absent, empty and malformed readings", "[ams][afc][td1]") {
    Td1Helper afc;
    struct Row {
        const char* lane;
        bool scanned;
    };
    // In order on one lane: deltas over what it already holds.
    const Row rows[] = {
        {R"({"material":"PLA"})", false},
        {R"({"td1_color":"","td1_td":"","td1_scan_time":""})", false},
        {R"({"td1_color":"00FF00"})", true},
        {R"({"td1_color":"not-a-colour"})", true}, // changes nothing
        {R"({"td1_color":""})", false},            // clears the scan
    };
    for (const Row& row : rows) {
        INFO(row.lane);
        afc.feed_lane(nlohmann::json::parse(row.lane));
        const SlotInfo slot = afc.get_slot_info(0);
        REQUIRE(slot.has_scan() == row.scanned);
        if (row.scanned) {
            CHECK(*slot.scanned_color_rgb == 0x00FF00);
        } else {
            CHECK(slot.scanned_td < 0.0f);
        }
    }
}
