// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_tag_controller.h"

#include <spdlog/spdlog.h>

#include <chrono>

#include "hv/json.hpp"

namespace helix::spool_tags {

SpoolTagController& controller() {
    static SpoolTagController instance([] {
        using namespace std::chrono;
        return duration<double>(steady_clock::now().time_since_epoch()).count();
    });
    return instance;
}

SpoolTagController::SpoolTagController(Clock clock) : clock_(std::move(clock)) {}

void SpoolTagController::attach(Rpc rpc, Applier apply) {
    detach();
    rpc_ = std::move(rpc);
    apply_ = std::move(apply);
    may_lease_ = false;
    attached_ = true;
    session_ = std::make_shared<int>(0);
    sync_lease();
    changed();
}

void SpoolTagController::detach() {
    const bool was = attached_ || state_.provider >= 0;
    // Ended first: the lease-0 answer may fold a frame on the way back.
    attached_ = false;
    if (holding_ && rpc_) {
        holding_ = false;
        send_lease(0);
    }
    rpc_ = nullptr;
    apply_ = nullptr;
    session_.reset();
    holding_ = false;
    state_ = ScanState{};
    if (was) {
        changed();
    }
}

bool SpoolTagController::update_from_status(const nlohmann::json& status) {
    if (!attached_ || !apply(state_, status)) {
        return false;
    }
    sync_lease();
    changed();
    return true;
}

void SpoolTagController::set_may_lease(bool may_lease) {
    if (may_lease_ == may_lease) {
        return;
    }
    may_lease_ = may_lease;
    sync_lease();
    changed();
}

void SpoolTagController::tick() {
    sync_lease();
}

void SpoolTagController::set_lease_wanted(bool wanted) {
    if (lease_wanted_ == wanted) {
        return;
    }
    lease_wanted_ = wanted;
    sync_lease();
    changed();
}

bool SpoolTagController::draws_picker() const {
    return available() && holding_ && state_.pending && state_.last.has_value() &&
           state_.screen == lease_client(state_);
}

bool SpoolTagController::pick(int slot_index, const std::string& lane) {
    if (!available() || !state_.pending || !state_.last) {
        return false;
    }
    const PickPlan plan = plan_pick(state_, lane);
    if (plan.source_assigns) {
        spdlog::info("[SpoolTags] slot {} ({}): the tag source assigns its slot {}", slot_index,
                     lane, plan.slot);
        send(Call::Assign, assign_params(plan.slot));
        return true;
    }
    if (!apply_) {
        return false;
    }
    spdlog::info("[SpoolTags] slot {} ({}): applied on this screen", slot_index, lane);
    const std::weak_ptr<int> session = session_;
    const std::string uid = state_.last->uid;
    apply_(slot_index, *state_.last,
           [this, session, lane, uid](std::optional<lane_tags::SpoolRef> spool) {
               if (session.expired()) {
                   return;
               }
               send(Call::Consumed, consumed_params(lane, uid, spool));
           });
    return true;
}

void SpoolTagController::cancel() {
    send(Call::Cancel, empty_params());
}

void SpoolTagController::create_spool() {
    send(Call::CreateSpool, empty_params());
}

void SpoolTagController::rescan(std::optional<int> source_slot) {
    send(Call::Rescan, rescan_params(source_slot));
}

bool SpoolTagController::wants_lease() const {
    return available() && may_lease_ && lease_wanted_;
}

void SpoolTagController::sync_lease() {
    if (!rpc_) {
        return;
    }
    if (!wants_lease()) {
        if (holding_) {
            holding_ = false;
            send_lease(0);
        }
        return;
    }
    const double since = clock_() - claimed_at_;
    const bool due = !holding_ || since >= kRenewS;
    // The source dropped the lease (a Klipper restart forgets every lease).
    const bool lost = holding_ && state_.screen != lease_client(state_) && since >= kReclaimS;
    if (due || lost) {
        // Recorded before the send: its answer may fold a status frame on the way back.
        holding_ = true;
        claimed_at_ = clock_();
        send_lease(kLeaseS);
    }
}

void SpoolTagController::send_lease(int seconds) {
    send(Call::Lease, lease_params(state_, seconds));
}

void SpoolTagController::send(Call call, nlohmann::json params,
                              std::function<void(const nlohmann::json&)> ok) {
    const std::string m = method(state_, call);
    if (!rpc_ || m.empty()) {
        return;
    }
    spdlog::debug("[SpoolTags] {} {}", m, params.dump());
    const std::weak_ptr<int> session = session_;
    rpc_(
        m, params,
        [session, ok = std::move(ok)](const nlohmann::json& result) {
            if (!session.expired() && ok) {
                ok(result);
            }
        },
        [m](const std::string& message) { spdlog::warn("[SpoolTags] {} failed: {}", m, message); });
}

void SpoolTagController::changed() {
    if (on_change_) {
        on_change_();
    }
}

} // namespace helix::spool_tags
