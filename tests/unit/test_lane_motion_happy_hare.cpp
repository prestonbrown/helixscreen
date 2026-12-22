// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_types.h"
#include "core/update_queue.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
struct HappyHareMotionFixture : HelixTestFixture {
    AmsBackendHappyHareTestHelper hh;
    HappyHareMotionFixture() {
        hh.initialize_test_gates(4);
    }
    ~HappyHareMotionFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }
};
} // namespace

// Happy Hare drives the selected gate's motor on its own while it preloads a
// newly inserted spool ("Preload") or checks gates ("Checking"); the lane
// shows that motion only while the gate holds filament.
TEST_CASE_METHOD(HappyHareMotionFixture,
                 "Happy Hare: preloading or checking the selected gate reports motion",
                 "[happy_hare][ace_motion][ams]") {
    auto frame = [](const char* action, int gate) {
        return nlohmann::json{{"gate", gate},           {"tool", -1},
                              {"filament", "Unloaded"}, {"action", action},
                              {"filament_pos", 0},      {"gate_status", {1, 0, 1, 1}},
                              {"ttg_map", {0, 1, 2, 3}}};
    };
    auto motion = [&](int slot) { return hh.get_slot_info(slot).motion; };

    hh.feed_mmu_status(frame("Preload", 2));
    CHECK(motion(2) == LaneMotion::TowardHub);
    CHECK(motion(0) == LaneMotion::None);
    CHECK(motion(3) == LaneMotion::None);

    hh.feed_mmu_status(frame("Checking", 3));
    CHECK(motion(3) == LaneMotion::TowardHub);
    CHECK(motion(2) == LaneMotion::None);

    // Idle clears it, an empty gate never shows motion, and a full load is the
    // operation stream's, not lane motion.
    for (auto [action, gate] :
         {std::pair{"Idle", 3}, std::pair{"Checking", 1}, std::pair{"Loading", 2}}) {
        CAPTURE(action, gate);
        hh.feed_mmu_status(frame(action, gate));
        CHECK(motion(gate) == LaneMotion::None);
    }
}
