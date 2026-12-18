// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_snapmaker_nozzle_properties.cpp
 * @brief The U1's per-head nozzle call: option text, the params a pick sends, and
 *        how the firmware's reply is read.
 */

#include "snapmaker_nozzle_properties.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
using namespace helix::snapmaker::nozzle;

namespace {

Nozzle nozzle_of(double mm, const char* type) {
    return Nozzle{mm, std::string(type)};
}

Nozzle diameter_only(double mm) {
    return Nozzle{mm, std::nullopt};
}

Nozzle flow_only(const char* type) {
    return Nozzle{std::nullopt, std::string(type)};
}

} // namespace

TEST_CASE("nozzle choices are the sizes and flow types the firmware accepts",
          "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(diameter_options() == std::vector<std::string>{"0.2 mm", "0.4 mm", "0.6 mm", "0.8 mm"});
    CHECK(flow_options() == std::vector<std::string>{"Standard", "High Flow"});
}

TEST_CASE("a reported value is shown as its option", "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(diameter_option(0.6) == "0.6 mm");
    CHECK(diameter_option(static_cast<double>(0.2f)) == "0.2 mm");
    CHECK(diameter_option(0.25).empty());
    CHECK(diameter_option(1.0).empty());
    CHECK(flow_option("standard") == "Standard");
    CHECK(flow_option("high_flow") == "High Flow");
    CHECK(flow_option("High Flow").empty());
    CHECK(flow_option("").empty());
}

TEST_CASE("an option names the value it sends, exactly", "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(diameter_from_option("0.2 mm") == std::optional<double>(0.2));
    CHECK(diameter_from_option("0.8 mm") == std::optional<double>(0.8));
    CHECK_FALSE(diameter_from_option("0.25 mm").has_value());
    CHECK_FALSE(diameter_from_option("0.4").has_value());
    CHECK(volume_type_from_option("High Flow") == std::optional<std::string>("high_flow"));
    CHECK(volume_type_from_option("Standard") == std::optional<std::string>("standard"));
    CHECK_FALSE(volume_type_from_option("high_flow").has_value());

    for (const double mm : kDiameters) {
        CHECK(diameter_from_option(diameter_option(mm)) == std::optional<double>(mm));
    }
}

TEST_CASE("the flow type can be changed where it matters",
          "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(flow_selectable(nozzle_of(0.4, "standard")));
    CHECK(flow_selectable(nozzle_of(0.4, "high_flow")));
    // A head must always be able to leave High Flow.
    CHECK(flow_selectable(nozzle_of(0.6, "high_flow")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.2, "standard")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.6, "standard")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.8, "standard")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.5, "high_flow")));
    CHECK_FALSE(flow_selectable(flow_only("high_flow")));
}

TEST_CASE("a pick builds the params the firmware needs", "[snapmaker][nozzle][nozzle_properties]") {
    SECTION("a new size sends the size alone") {
        const auto p = change_params(2, nozzle_of(0.4, "standard"), diameter_only(0.6));
        REQUIRE(p.has_value());
        CHECK(*p == json{{"extruder", 2}, {"diameter", 0.6}});
    }
    SECTION("a flow pick names the head's own size, as the firmware requires one") {
        const auto p = change_params(0, nozzle_of(0.4, "standard"), flow_only("high_flow"));
        REQUIRE(p.has_value());
        CHECK(*p == json{{"extruder", 0}, {"diameter", 0.4}, {"volume_type", "high_flow"}});
    }
    SECTION("a head with no usable size sends nothing, a flow type included") {
        CHECK_FALSE(change_params(1, Nozzle{}, flow_only("standard")).has_value());
        CHECK_FALSE(change_params(1, diameter_only(0.5), flow_only("high_flow")).has_value());
        CHECK_FALSE(change_params(1, Nozzle{}, flow_only("high_flow")).has_value());
    }
    SECTION("leaving 0.4 mm takes a High Flow head back to standard flow") {
        for (const double mm : {0.2, 0.6, 0.8}) {
            CAPTURE(mm);
            const auto p = change_params(3, nozzle_of(0.4, "high_flow"), diameter_only(mm));
            REQUIRE(p.has_value());
            CHECK(*p == json{{"extruder", 3}, {"diameter", mm}, {"volume_type", "standard"}});
        }
    }
    SECTION("a head stuck on High Flow away from 0.4 mm can leave it but not re-enter") {
        const auto leave = change_params(1, nozzle_of(0.6, "high_flow"), flow_only("standard"));
        REQUIRE(leave.has_value());
        CHECK(*leave == json{{"extruder", 1}, {"diameter", 0.6}, {"volume_type", "standard"}});
        CHECK_FALSE(change_params(1, nozzle_of(0.6, "standard"), flow_only("high_flow")));
    }
    SECTION("a pick equal to the report sends nothing") {
        CHECK_FALSE(change_params(0, nozzle_of(0.4, "standard"), diameter_only(0.4)));
        CHECK_FALSE(change_params(0, nozzle_of(0.4, "standard"), flow_only("standard")));
        CHECK_FALSE(change_params(0, nozzle_of(0.4, "standard"), nozzle_of(0.4, "standard")));
        // A float reading of 0.2 is the 0.2 option, and writing 0.2 again would
        // needlessly clear the head's filament info.
        CHECK_FALSE(change_params(0, diameter_only(static_cast<double>(0.2f)), diameter_only(0.2)));
        CHECK_FALSE(change_params(0, nozzle_of(0.4, "standard"), Nozzle{}));
    }
    SECTION("a head that has not reported its size differs from any pick") {
        const auto p = change_params(3, Nozzle{}, diameter_only(0.2));
        REQUIRE(p.has_value());
        CHECK(*p == json{{"extruder", 3}, {"diameter", 0.2}});
    }
    SECTION("a size the firmware does not list is never sent") {
        CHECK_FALSE(change_params(0, nozzle_of(0.4, "standard"), diameter_only(0.5)));
    }
}

TEST_CASE("the firmware's reply is read from the message or its result",
          "[snapmaker][nozzle][nozzle_properties]") {
    SECTION("success, whole or bare") {
        CHECK(read_reply(json{{"jsonrpc", "2.0"}, {"id", 7}, {"result", {{"state", "success"}}}})
                  .kind == ReplyKind::Accepted);
        CHECK(read_reply(json{{"state", "success"}}).kind == ReplyKind::Accepted);
    }
    SECTION("a refusal carries the firmware's words") {
        const Reply r =
            read_reply(json{{"result",
                             {{"state", "error"},
                              {"message", "Cannot change nozzle properties during printing!"}}}});
        CHECK(r.kind == ReplyKind::Refused);
        CHECK(r.message == "Cannot change nozzle properties during printing!");

        const Reply bare = read_reply(json{{"state", "error"}});
        CHECK(bare.kind == ReplyKind::Refused);
        CHECK(bare.message.empty());
    }
    SECTION("any other shape is unexpected") {
        CHECK(read_reply(json{{"result", "ok"}}).kind == ReplyKind::Unexpected);
        CHECK(read_reply(json::object()).kind == ReplyKind::Unexpected);
        CHECK(read_reply(json{{"state", "busy"}}).kind == ReplyKind::Unexpected);
        CHECK(read_reply(json{{"state", 1}}).kind == ReplyKind::Unexpected);
        CHECK(read_reply(json(nullptr)).kind == ReplyKind::Unexpected);
    }
}
