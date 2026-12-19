// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_tag_controller.h"

#include "app_globals.h"
#include "local_spool_ref.h"
#include "printer_state.h"

#include <spdlog/fmt/fmt.h>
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

std::string scan_key(const ScanState& state) {
    if (!state.pending || !state.last) {
        return "";
    }
    const Scan& s = *state.last;
    return fmt::format("{}|{}|{}", s.uid, s.time, s.spoolman_id.value_or(0));
}

SpoolSourceKind spool_source_kind() {
    return select_spool_source(get_printer_state().is_spoolman_available(),
                               controller().available() ? controller().state().registry
                                                        : RegistryState::Off);
}

SpoolTagController::SpoolTagController(Clock clock) : clock_(std::move(clock)) {}

void SpoolTagController::attach(Rpc rpc, Applier apply, LaneNamer registry_lane) {
    detach();
    rpc_ = std::move(rpc);
    apply_ = std::move(apply);
    registry_lane_ = std::move(registry_lane);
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
    registry_lane_ = nullptr;
    session_.reset();
    holding_ = false;
    armed_.reset();
    assigned_.clear();
    picked_key_.clear();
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
    take_armed_scan();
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

bool SpoolTagController::links_registry_spools() const {
    return registry_lane_ && available() && state_.registry == RegistryState::Active;
}

bool SpoolTagController::pick(int slot_index, const std::string& lane) {
    if (!available() || !state_.pending || !state_.last) {
        return false;
    }
    if (!plan_pick(state_, lane).source_assigns && !apply_) {
        return false;
    }
    picked_key_ = scan_key(state_);
    const Scan scan = *state_.last;
    // The registry remembers every spool a tag is read from, so a tag with none gets one
    // before the lane takes it. Without one the tag's own data still goes on the lane.
    if (links_registry_spools() && !scan.spoolman_id && !spool_registry::local_id(scan.spool_ref) &&
        state_.choices && state_.choices->create_spool) {
        send(
            Call::CreateSpool, create_spool_params(scan.uid),
            [this, slot_index, lane, scan](const nlohmann::json& reply) {
                Scan made = scan;
                made.spool_ref = reply_spool_ref(reply);
                place(slot_index, lane, std::move(made));
            },
            [this, slot_index, lane, scan](const std::string&) { place(slot_index, lane, scan); });
        return true;
    }
    place(slot_index, lane, scan);
    return true;
}

void SpoolTagController::place(int slot_index, const std::string& lane, Scan scan) {
    if (!links_registry_spools() || !spool_registry::local_id(scan.spool_ref)) {
        scan.spool_ref.reset();
    }
    const std::weak_ptr<int> session = session_;
    const PickPlan plan = plan_pick(state_, lane);
    if (plan.source_assigns) {
        spdlog::info("[SpoolTags] slot {} ({}): the tag source assigns its slot {}", slot_index,
                     lane, plan.slot);
        send(Call::Assign, assign_params(plan.slot),
             [this, session, slot_index, scan](const nlohmann::json& reply) {
                 Scan assigned = scan;
                 if (links_registry_spools()) {
                     if (const auto ref = reply_spool_ref(reply); spool_registry::local_id(ref)) {
                         assigned.spool_ref = ref;
                     }
                 }
                 assigned_[slot_index] = assigned;
                 changed();
                 // A spool Spoolman knows reaches the lane from Spoolman. Without one,
                 // this screen lays the tag, or its registry spool, over what the source
                 // wrote, which may be no more than material and color.
                 if (!assigned.spoolman_id && apply_) {
                     apply_(slot_index, assigned,
                            [this, session, slot_index,
                             assigned](std::optional<lane_tags::SpoolRef> spool) {
                                if (!session.expired()) {
                                    placed(slot_index, assigned, spool);
                                }
                            });
                 }
             });
        return;
    }
    if (!apply_) {
        return;
    }
    spdlog::info("[SpoolTags] slot {} ({}): applied on this screen", slot_index, lane);
    apply_(slot_index, scan,
           [this, session, slot_index, lane, scan](std::optional<lane_tags::SpoolRef> spool) {
               if (session.expired()) {
                   return;
               }
               placed(slot_index, scan, spool);
               // The registry files the spool under the lane, so it needs a name for it.
               const std::string told =
                   lane.empty() && links_registry_spools() ? registry_lane_(slot_index) : lane;
               send(Call::Consumed, consumed_params(told, scan.uid, spool));
           });
}

void SpoolTagController::placed(int slot_index, Scan scan,
                                const std::optional<lane_tags::SpoolRef>& spool) {
    // The spool the lane was linked to, which is none when its record could not be used.
    scan.spool_ref = spool_registry::local_id(spool) ? spool : std::nullopt;
    assigned_[slot_index] = std::move(scan);
    changed();
}

bool SpoolTagController::assign_source_slot(int source_slot) {
    if (!available() || !state_.pending || !state_.last) {
        return false;
    }
    picked_key_ = scan_key(state_);
    send(Call::Assign, assign_params(source_slot));
    return true;
}

void SpoolTagController::arm(int slot_index, const std::string& lane) {
    armed_ = Armed{slot_index, lane, clock_() + kArmS, scan_key(state_)};
    changed();
}

void SpoolTagController::disarm() {
    if (armed_) {
        armed_.reset();
        changed();
    }
}

bool SpoolTagController::armed() const {
    return armed_ && clock_() < armed_->until;
}

std::optional<Scan> SpoolTagController::assigned_scan(int slot_index) const {
    const auto it = assigned_.find(slot_index);
    if (it == assigned_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool SpoolTagController::picked() const {
    const std::string key = scan_key(state_);
    return !key.empty() && key == picked_key_;
}

void SpoolTagController::take_armed_scan() {
    if (!armed_) {
        return;
    }
    if (clock_() >= armed_->until) {
        armed_.reset();
        return;
    }
    const std::string key = scan_key(state_);
    if (key.empty() || key == armed_->stale_key) {
        return;
    }
    const Armed a = *armed_;
    armed_.reset();
    pick(a.slot_index, a.lane);
}

void SpoolTagController::cancel() {
    send(Call::Cancel, empty_params());
}

void SpoolTagController::create_spool() {
    send(Call::CreateSpool, create_spool_params(state_.last ? state_.last->uid : ""));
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
                              std::function<void(const nlohmann::json&)> ok,
                              std::function<void(const std::string&)> fail) {
    const std::string m = method(state_, call);
    if (!rpc_ || m.empty()) {
        if (fail) {
            fail("The spool source is not available");
        }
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
        [m, session, fail = std::move(fail)](const std::string& message) {
            spdlog::warn("[SpoolTags] {} failed: {}", m, message);
            if (!session.expired() && fail) {
                fail(message);
            }
        });
}

void SpoolTagController::request(Call call, nlohmann::json params,
                                 std::function<void(const nlohmann::json&)> ok,
                                 std::function<void(const std::string&)> fail) {
    send(call, std::move(params), std::move(ok), std::move(fail));
}

void SpoolTagController::changed() {
    if (on_change_) {
        on_change_();
    }
}

} // namespace helix::spool_tags
