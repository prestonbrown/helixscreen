// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AFC stuck-action timeout (#1188).
//
// AFC's busy state is re-derived from the firmware-echoed state string on every
// status frame, so when the terminating frame never arrives — a macro that
// silently never completes, a WebSocket bounce mid-toolchange, a Klipper
// shutdown — the UI stays pinned in a busy state forever. A per-action ERROR
// budget unsticks it.
//
// The latch is the AFC-specific part: setting ERROR alone would be undone by the
// very next frame, whose "Loading" maps straight back to LOADING and restarts
// the clock, flapping between busy and ERROR indefinitely. These tests pin the
// latch, its release conditions, and the fact that the clock is stamped once per
// frame rather than inside apply_state_string().
//
// The clock is faked by back-dating action_start_time_ — no sleeps.

#include "ui_test_utils.h"

#include "ams_backend_afc.h"
#include "ams_types.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/scoped_language.h"

#include <chrono>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono;

namespace helix {

class AfcActionTimeoutHelper : public AmsBackendAfc {
  public:
    /// @param with_lanes false leaves the slot registry uninitialized, which is
    ///        the shape get_system_info() short-circuits on.
    explicit AfcActionTimeoutHelper(bool with_lanes = true) : AmsBackendAfc(nullptr, nullptr) {
        if (with_lanes) {
            std::vector<std::string> lanes{"lane1", "lane2"};
            AfcTestAccess::initialize_slots(*this, lanes);
        }
    }

    /// Feed a status frame carrying only AFC.current_state, the authoritative
    /// state field. Goes through the real handle_status() path.
    void feed_state(const std::string& current_state) {
        nlohmann::json afc;
        afc["current_state"] = current_state;
        feed_afc(afc);
    }

    void feed_afc(const nlohmann::json& afc_data) {
        nlohmann::json params;
        params["AFC"] = afc_data;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    /// Back-date the action clock so the budget has "elapsed" without sleeping.
    void age_action(seconds elapsed) {
        std::lock_guard<std::mutex> lock(mutex_);
        AfcTestAccess::action_start_time(*this) = steady_clock::now() - elapsed;
    }

    [[nodiscard]] AmsAction action() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return system_info_.action;
    }

    [[nodiscard]] std::string detail() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return system_info_.operation_detail;
    }

    [[nodiscard]] bool latched() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return AfcTestAccess::timed_out_state(*this).has_value();
    }

    [[nodiscard]] steady_clock::time_point action_stamp() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return AfcTestAccess::action_start_time(*this);
    }
};
} // namespace helix

namespace {

bool ends_with_timed_out(const std::string& s) {
    const std::string suffix = " (timed out)";
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

// Budgets

TEST_CASE("AFC busy state surfaces ERROR only past its action's budget", "[ams][afc][timeout]") {
    struct Row {
        const char* state;
        seconds age;
        AmsAction action;
    };
    const Row rows[] = {
        {"Loading", seconds(60), AmsAction::LOADING},
        {"Loading", seconds(200), AmsAction::ERROR},
        {"Unloading", seconds(120), AmsAction::UNLOADING}, // past the 120s default
        {"Unloading", seconds(200), AmsAction::ERROR},
        // A toolchange with cut, poop, kick, brush and purge runs over a minute.
        {"ToolSwap", seconds(200), AmsAction::SELECTING},
        {"ToolSwap", seconds(400), AmsAction::ERROR},
        // PAUSED waits on the user, indefinitely.
        {"Paused", hours(4), AmsAction::PAUSED},
        {"Idle", hours(1), AmsAction::IDLE},
    };
    for (const Row& row : rows) {
        CAPTURE(row.state, row.age.count());
        AfcActionTimeoutHelper h;
        h.feed_state(row.state);
        h.age_action(row.age);
        h.feed_state(row.state);

        const bool timed_out = row.action == AmsAction::ERROR;
        CHECK(h.action() == row.action);
        CHECK(h.latched() == timed_out);
        // The detail names what was happening when the budget ran out.
        CHECK(ends_with_timed_out(h.detail()) == timed_out);
        CHECK(h.get_system_info().action == row.action);
    }
}

// Latch — the AFC-specific anti-flap

TEST_CASE("AFC repeating the timed-out state keeps ERROR and does not restart the clock",
          "[ams][afc][timeout][i18n]") {
    lv_init_safe();
    // Without the latch, the next frame's "Loading" maps straight back to
    // LOADING, the frame-level action change restarts the clock, and the
    // backend flaps busy -> ERROR -> busy forever: a modal storm.
    AfcActionTimeoutHelper h;

    h.feed_state("Loading");
    h.age_action(seconds(200));
    h.feed_state("Loading");
    REQUIRE(h.action() == AmsAction::ERROR);
    REQUIRE(h.latched());

    const auto stamp_after_timeout = h.action_stamp();
    const std::string detail_after_timeout = h.detail();

    // A real feed repeats the state on every delta.
    for (int i = 0; i < 6; ++i) {
        h.feed_state("Loading");
        REQUIRE(h.action() == AmsAction::ERROR);
    }

    REQUIRE(h.latched());
    REQUIRE(h.action_stamp() == stamp_after_timeout);
    REQUIRE(h.detail() == detail_after_timeout);
    // A language switch re-words the latched line, and the next frame keeps it.
    REQUIRE(detail_after_timeout == "Loading (timed out)");
    helix::ScopedLanguage fr("fr");
    h.refresh_translated_texts();
    h.feed_state("Loading");
    CHECK(h.detail() == "Chargement (délai dépassé)");
}

TEST_CASE("AFC reporting a different state releases the latch with a full budget",
          "[ams][afc][timeout]") {
    AfcActionTimeoutHelper h;

    h.feed_state("Loading");
    h.age_action(seconds(200));
    h.feed_state("Loading");
    REQUIRE(h.action() == AmsAction::ERROR);

    h.feed_state("Unloading");
    REQUIRE_FALSE(h.latched());
    REQUIRE(h.action() == AmsAction::UNLOADING);

    // Its own clock, not the blown one.
    h.feed_state("Unloading");
    REQUIRE(h.action() == AmsAction::UNLOADING);
}

TEST_CASE("AFC clear_fault drops the timeout latch", "[ams][afc][timeout]") {
    // The user dismissed the error modal; AFC gets RESET_FAILURE +
    // AFC_CLEAR_MESSAGE. If AFC is genuinely still stuck the clock simply
    // restarts and re-fires after a full budget, which is bounded.
    AfcActionTimeoutHelper h;

    h.feed_state("Loading");
    h.age_action(seconds(200));
    h.feed_state("Loading");
    REQUIRE(h.latched());

    h.clear_fault(0);
    REQUIRE_FALSE(h.latched());

    h.feed_state("Loading");
    REQUIRE(h.action() == AmsAction::LOADING);
}

// Where the clock is stamped

TEST_CASE("AFC legacy 'status' and authoritative 'current_state' in one frame share a clock",
          "[ams][afc][timeout]") {
    // apply_afc_state() applies "status" then "current_state" within a single
    // frame. A per-apply_state_string() stamp would see those two disagree and
    // reset the clock on every frame; the frame-level comparison does not.
    AfcActionTimeoutHelper h;

    nlohmann::json afc;
    afc["status"] = "Idle";
    afc["current_state"] = "Loading";
    h.feed_afc(afc);
    REQUIRE(h.action() == AmsAction::LOADING);

    h.age_action(seconds(200));
    h.feed_afc(afc);
    REQUIRE(h.action() == AmsAction::ERROR);
}

// get_system_info() is the only clock while the printer is silent, and it must
// check before its early return for a backend with no lanes.
TEST_CASE("AFC get_system_info surfaces the timeout with no status update", "[ams][afc][timeout]") {
    for (const bool with_lanes : {true, false}) {
        CAPTURE(with_lanes);
        AfcActionTimeoutHelper h(with_lanes);

        h.feed_state("Loading");
        REQUIRE(h.action() == AmsAction::LOADING);
        h.age_action(seconds(200));

        const auto info = h.get_system_info();
        CHECK(info.action == AmsAction::ERROR);
        CHECK(ends_with_timed_out(info.operation_detail));
        CHECK(h.latched());
    }
}

TEST_CASE("AFC stuck lane change names no incoming lane while the timeout latch holds",
          "[ams][afc][timeout][spool_spin]") {
    // Every frame names next_lane as the load's target again, ahead of the
    // latch; the latch has to take the target back with the action, or the
    // failed change keeps drawing its path to the lane it never reached.
    AfcActionTimeoutHelper h;

    h.feed_afc({{"current_state", "Unloading"}, {"next_lane", "lane2"}});
    REQUIRE(h.get_system_info().pending_target_slot == 1);

    h.age_action(seconds(200));
    h.feed_state("Unloading");
    REQUIRE(h.action() == AmsAction::ERROR);
    REQUIRE(h.latched());

    h.feed_state("Unloading");
    REQUIRE(h.action() == AmsAction::ERROR);
    CHECK(h.get_system_info().pending_target_slot == -1);
    CHECK(h.get_system_info().path_active_slot() == -1);
}
