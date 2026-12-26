// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// How long AFC may report each of its states before the engine calls it stuck (#1188).

#include "ams_backend_afc.h"
#include "ams_types.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/ams_job_test_access.h"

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
    AfcActionTimeoutHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> lanes{"lane1", "lane2"};
        AfcTestAccess::initialize_slots(*this, lanes);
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
        AmsJobTestAccess::since(job_) = steady_clock::now() - elapsed;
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
        return job_.stuck();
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

TEST_CASE("AFC clear_fault drops the timeout latch", "[ams][afc][timeout]") {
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

TEST_CASE("AFC stuck lane change names no incoming lane while the timeout latch holds",
          "[ams][afc][timeout][spool_spin]") {
    // Every frame names next_lane as the target again.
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
