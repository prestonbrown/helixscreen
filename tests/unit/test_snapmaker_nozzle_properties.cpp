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

TEST_CASE("each nozzle option names exactly one firmware value, both ways",
          "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(diameter_options() == std::vector<std::string>{"0.2 mm", "0.4 mm", "0.6 mm", "0.8 mm"});
    CHECK(flow_options() == std::vector<std::string>{"Standard", "High Flow"});

    for (const auto& [mm, option] :
         {std::pair{0.2, "0.2 mm"}, {0.4, "0.4 mm"}, {0.6, "0.6 mm"}, {0.8, "0.8 mm"}}) {
        CAPTURE(mm);
        CHECK(diameter_option(mm) == option);
        CHECK(diameter_from_option(option) == std::optional<double>(mm));
    }
    CHECK(diameter_option(static_cast<double>(0.2f)) == "0.2 mm");
    CHECK(diameter_option(0.25).empty());
    CHECK(diameter_option(1.0).empty());
    CHECK_FALSE(diameter_from_option("0.25 mm").has_value());
    CHECK_FALSE(diameter_from_option("0.4").has_value());

    for (const auto& [value, option] :
         {std::pair{"standard", "Standard"}, {"high_flow", "High Flow"}}) {
        CAPTURE(value);
        CHECK(flow_option(value) == option);
        CHECK(volume_type_from_option(option) == std::optional<std::string>(value));
    }
    CHECK(flow_option("High Flow").empty());
    CHECK(flow_option("").empty());
    CHECK_FALSE(volume_type_from_option("high_flow").has_value());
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
    struct Row {
        const char* name;
        int head;
        Nozzle report;
        Nozzle pick;
        json params; // null: nothing is sent
    };
    const Nozzle standard = nozzle_of(0.4, "standard");
    const Nozzle high = nozzle_of(0.4, "high_flow");
    const Row rows[] = {
        {"a new size sends the size alone",
         2,
         standard,
         diameter_only(0.6),
         {{"extruder", 2}, {"diameter", 0.6}}},
        {"a flow pick names the head's own size",
         0,
         standard,
         flow_only("high_flow"),
         {{"extruder", 0}, {"diameter", 0.4}, {"volume_type", "high_flow"}}},
        {"no size reported", 1, Nozzle{}, flow_only("standard"), nullptr},
        {"no usable size", 1, diameter_only(0.5), flow_only("high_flow"), nullptr},
        {"leaving 0.4 for 0.2 drops High Flow",
         3,
         high,
         diameter_only(0.2),
         {{"extruder", 3}, {"diameter", 0.2}, {"volume_type", "standard"}}},
        {"leaving 0.4 for 0.8 drops High Flow",
         3,
         high,
         diameter_only(0.8),
         {{"extruder", 3}, {"diameter", 0.8}, {"volume_type", "standard"}}},
        {"stuck on High Flow can leave it",
         1,
         nozzle_of(0.6, "high_flow"),
         flow_only("standard"),
         {{"extruder", 1}, {"diameter", 0.6}, {"volume_type", "standard"}}},
        {"but not enter it", 1, nozzle_of(0.6, "standard"), flow_only("high_flow"), nullptr},
        {"same size", 0, standard, diameter_only(0.4), nullptr},
        {"same flow", 0, standard, flow_only("standard"), nullptr},
        {"same both", 0, standard, standard, nullptr},
        // Writing 0.2 again would needlessly clear the head's filament info.
        {"a float 0.2 reading is the 0.2 option", 0, diameter_only(static_cast<double>(0.2f)),
         diameter_only(0.2), nullptr},
        {"nothing picked", 0, standard, Nozzle{}, nullptr},
        {"unreported size differs from any pick",
         3,
         Nozzle{},
         diameter_only(0.2),
         {{"extruder", 3}, {"diameter", 0.2}}},
        {"an unlisted size is never sent", 0, standard, diameter_only(0.5), nullptr},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto p = change_params(r.head, r.report, r.pick);
        CHECK(p.value_or(json()) == r.params);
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
