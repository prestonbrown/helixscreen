// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_layer_pause.cpp
 * @brief Tests for scheduling a pause into a running print (#1703).
 *
 * helix::layer_pause owns which macros offer the feature, the gcode each action
 * sends, where the schedule reads back from, and which reason the UI shows.
 * The printer reaches it only through its object list here, the way discovery
 * reaches it.
 */

#include "layer_pause.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
namespace lp = helix::layer_pause;

namespace {

json state(bool next, bool at, int layer) {
    return {{"pause_next_layer", {{"enable", next}, {"call", "PAUSE"}}},
            {"pause_at_layer", {{"enable", at}, {"layer", layer}, {"call", "PAUSE"}}}};
}

} // namespace

TEST_CASE("layer_pause: commands leave the configured pause call alone", "[layer_pause]") {
    CHECK(lp::schedule_next_layer_command() == "SET_PAUSE_NEXT_LAYER ENABLE=1");
    CHECK(lp::cancel_next_layer_command() == "SET_PAUSE_NEXT_LAYER ENABLE=0");
    CHECK(lp::schedule_at_layer_command(80) == "SET_PAUSE_AT_LAYER ENABLE=1 LAYER=80");
    CHECK(lp::cancel_at_layer_command() == "SET_PAUSE_AT_LAYER ENABLE=0");
}

TEST_CASE("layer_pause: tracker with read-back", "[layer_pause]") {
    lp::Tracker t;
    CHECK(t.apply_status(state(false, true, 30)));
    CHECK(t.has_readback());
    CHECK(t.effective().at_layer == 30);
    CHECK_FALSE(t.apply_status(state(false, true, 30)));
    CHECK_FALSE(t.apply_status(json{{"unrelated", 1}}));

    // The macros report their own firing; layers do not expire it, and it
    // outlives a new print as the macro state does.
    CHECK_FALSE(t.on_layer(31));
    t.reset_for_new_print();
    CHECK(t.effective().at_layer == 30);
    CHECK(t.apply_status(state(false, false, 30)));
    CHECK(t.effective().at_layer == 0);

    // A sent command shows at once.
    t.note_next_layer(true, 3);
    CHECK(t.effective().next_layer);

    t.reset();
    CHECK_FALSE(t.has_readback());
    CHECK_FALSE(t.effective().any());
}

TEST_CASE("layer_pause: availability reasons in order", "[layer_pause]") {
    using A = lp::Availability;
    CHECK(lp::classify(false, true, 3, 100) == A::Hidden);
    CHECK(lp::classify(true, false, 3, 100) == A::NoLayerData);
    CHECK(lp::classify(true, true, 0, 0) == A::NoLayerData);
    CHECK(lp::classify(true, true, 100, 100) == A::LastLayer);
    CHECK(lp::classify(true, true, 99, 100) == A::Ready);
    CHECK(lp::classify(true, true, 0, 100) == A::Ready);
}
