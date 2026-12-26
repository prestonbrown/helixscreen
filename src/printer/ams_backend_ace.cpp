// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_ACE

/**
 * @file ams_backend_ace.cpp
 * @brief ACE (AnyCubic ACE Pro) backend implementation
 *
 * Primary path: WebSocket subscription to ace Klipper object (ValgACE).
 * Fallback path: REST polling via /server/ace/ endpoints (BunnyACE/DuckACE).
 * See ams_backend_ace.h for full documentation.
 */

#include "ams_backend_ace.h"

#include "ams_bypass_policy.h"
#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_status_json.h"
#include "ams_tool_map_sync.h"
#include "core/run_after.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "dryer_request.h"
#include "exception_policy.h"
#include "filament_op_slot_resolver.h"
#include "filament_variants.h"
#include "helix_thread.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_record_home.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "macro_choice.h"
#include "notice.h"
#include "post_op_cooldown_manager.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "rest_response.h"
#include "settings_manager.h"
#include "spdlog/spdlog.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <string_view>
#include <tuple>

namespace helix {

using json = nlohmann::json;

/// Max consecutive /server/ace/info failures before giving up on REST fallback
static constexpr int kMaxInfoFetchFailures = 3;

/// The REST bridge's data endpoints, pinned to instance 0. Asked for no
/// instance, the ACEPRO bridge serves the instance whose number equals
/// current_index, a tool number, so the unit it serves would follow the seat.
/// Other bridges ignore the argument.
static constexpr const char* kRestStatusPath = "/server/ace/status?instance=0";
static constexpr const char* kRestSlotsPath = "/server/ace/slots?instance=0";

/// The registration name of the plugin's vendor state listener.
static constexpr const char* kVendorStateHandler = "ace_vendor_state";

namespace {
/// Whether a REST data poll answered with data. The ACEPRO bridge answers an
/// instance it does not have with a result carrying only `error`, which is a
/// failed poll, not an empty unit.
bool rest_result_answered(const json& result) {
    return result.is_object() && !result.contains("error");
}

/// The result of a REST data poll that answered with data, else nullptr.
const json* rest_poll_result(const RestResponse& resp) {
    if (!resp.success) {
        return nullptr;
    }
    const json* result = json_util::find_member(resp.data, "result");
    return result && rest_result_answered(*result) ? result : nullptr;
}

/// The bypass wrapper names a stock ACE config defines.
const helix::BypassMacros kConventionalBypass{helix::ace::kBypassOnMacro,
                                              helix::ace::kBypassOffMacro};

/// The bypass pair after the owner's stored macro choices are applied.
helix::BypassMacros resolve_with_stored_bypass_choices(const helix::BypassMacros& detected) {
    const auto& settings = helix::SettingsManager::instance();
    return helix::resolve_bypass_macros(detected, settings.get_ace_bypass_on_macro(),
                                        settings.get_ace_bypass_off_macro());
}
} // namespace

namespace {

/// Product names by the protocol a unit states (`protocol`). The first row is
/// the default for an unknown or unstated protocol; its raw word is never shown.
struct ProductName {
    std::string_view protocol;
    const char* name;
};
constexpr ProductName kProductNames[] = {
    {"ace1_json", "ACE Pro"},
    {"ace2_proto", "ACE Pro 2"},
};
constexpr const char* kDefaultProductName = kProductNames[0].name;

/// The short product name for @p protocol.
const char* ace_unit_short_name(const std::string& protocol) {
    for (const auto& row : kProductNames) {
        if (row.protocol == protocol) {
            return row.name;
        }
    }
    return kDefaultProductName;
}

/// Whether @p key names an ACEPRO instance object (`ace_instance_...`).
bool has_instance_prefix(std::string_view key) {
    return key.substr(0, helix::ace::kInstanceObjectPrefix.size()) ==
           helix::ace::kInstanceObjectPrefix;
}

/// The last global slot index the unit walk can reach, or -1 with no slots yet.
int highest_slot_index(const AmsSystemInfo& info) {
    int highest = -1;
    for (const auto& unit : info.units) {
        highest = std::max(highest,
                           unit.first_slot_global_index + static_cast<int>(unit.slots.size()) - 1);
    }
    return highest;
}

/// Whether a status object carries real slot data: a non-empty `slots` array,
/// the exact key parse_ace_object reads.
bool object_carries_slots(const json& obj) {
    const json* slots = json_util::find_array(obj, "slots");
    return slots && !slots->empty();
}

} // namespace

// Construction / Destruction

nlohmann::json AmsBackendAce::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() != AmsType::ACE) {
        return objects;
    }
    // Subscribe the real detected object name(s) so slot colors, materials, status
    // and dryer state push live via get_status().
    if (hw.ace_object_names().empty()) {
        objects["ace"] = nullptr;
    } else {
        for (const auto& name : hw.ace_object_names()) {
            objects[name] = nullptr;
        }
    }
    return objects;
}

AmsBackendAce::AmsBackendAce(IMoonrakerAPI* api, IMoonrakerClient* client)
    : AmsSubscriptionBackend(api, client) {
    system_info_.type = AmsType::ACE;
    system_info_.type_name = "ACE";
    system_info_.supports_bypass = false;
}

AmsBackendAce::~AmsBackendAce() {
    stop_rest_fallback();
}

// AmsSubscriptionBackend Hooks

void AmsBackendAce::on_started() {
    spdlog::info("[ACE] Backend started — querying initial filament_hub/ace state via WebSocket");
    vendor_push_.reset();

    // A restart re-subscribes and re-parses from a fresh initial query, so
    // the insert edge re-baselines too: a prev status carried across a
    // disconnect would judge the first post-reconnect frame as an insert,
    // and an evidence map carried across a printer swap would compare
    // spools that never shared a bay.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        user_temps_.clear();
        prev_slot_status_.clear();
        edited_over_tag_.clear();
        park_states_.clear();
        hub_readings_.clear();
        hub_material_saved_.clear();
        last_spool_evidence_.clear();
        pending_insert_reads_.clear();
        unjudged_inserts_.clear();
        surface_ = Surface::SingleObject;
        rest_instance_ = 0;
        // The bootstrap answer restates every unit's status word, link, feed
        // assist and identity.
        for (auto& state : unit_states_) {
            state.forget_session();
        }
        // The load or unload's ack died with the old session, so nothing would end it.
        if (own_op_ != AmsAction::IDLE && (system_info_.action == AmsAction::LOADING ||
                                           system_info_.action == AmsAction::UNLOADING)) {
            system_info_.action = AmsAction::IDLE;
        }
        own_op_ = AmsAction::IDLE;
    }

    bool acepro = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        acepro = !discovered_instances_.empty() && api_ && client_;
        if (acepro) {
            remember_own_records_locked();
            override_store_.reset();
            lane_records_homeless_ = true;
        }
    }
    if (acepro) {
        ask_lane_sync();
    } else {
        open_lane_record_store("ace");
    }

    // start() refuses to run without a client, but a directly-constructed
    // backend (tests) reaches here with none and the query below would
    // dereference null (#1650).
    if (!client_) {
        spdlog::debug("[ACE] No Moonraker client — skipping initial status query");
        return;
    }

    helix::subscribe_vendor_state(*client_, kVendorStateHandler, kVendorPushVendor,
                                  lifetime_.token(),
                                  [this](const json& payload) { on_vendor_state(payload); });

    auto token = op_lifetime_.token();

    // Query all known Klipper object names directly (works if driver has
    // get_status()). Native Anycubic GoKlipper registers the object as
    // `filament_hub`; community ValgACE/BunnyACE/DuckACE register it as `ace`;
    json objects_to_query = json::object();
    objects_to_query["filament_hub"] = nullptr;
    objects_to_query["ace"] = nullptr;
    // Each ACEPRO unit is its own object. A unit left out of the query has no
    // slots until its spools next change; Moonraker ignores names it lacks.
    std::vector<std::string> instance_names;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        instance_names = discovered_instances_;
    }
    if (instance_names.empty()) {
        for (int n = 0; n < kSlotsPerUnit; ++n) {
            instance_names.push_back(ace_instance_key(n));
        }
    }
    for (const auto& name : instance_names) {
        objects_to_query[name] = nullptr;
    }

    json params = {{"objects", objects_to_query}};

    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token](const json& response) {
            // L081 Mechanism C: defer all member access (parse_ace_object,
            // info_fetched_, emit_event, start_rest_fallback) to main thread.
            // `this` capture is safe because the defer body checks the token
            // and skips if the owner has been destroyed.
            token.defer("AmsBackendAce::on_started_query", [this, response]() {
                // Prefer the native `filament_hub` key; fall back to the
                // community `ace` key. Commit to the subscription path ONLY
                // when the matched object actually carries slot data — a
                // manager-only object (ACEPRO driver: ace_instances/current_index,
                // no slots) must fall through to the REST bridge (#1069).
                const json* ace_data = nullptr;
                std::string matched_key;
                const json* status = json_util::find_path(response, "result", "status");
                if (status) {
                    ace_data = select_ace_object(*status, &matched_key);
                    if (lowest_ace_instance(*status)) {
                        // The ACEPRO surface, whether the instances carry the
                        // slots or only the REST bridge does.
                        std::lock_guard<std::mutex> lock(mutex_);
                        raise_surface_locked(Surface::AceProBridge);
                    }
                }

                if (ace_data) {
                    // Native/ValgACE path: got real data from get_status()
                    spdlog::info("[ACE] Klipper '{}' object has status data — "
                                 "using native WebSocket subscription",
                                 matched_key);
                    // A manager-shaped `ace` can ride the same response and
                    // states the seat (current_index); it is parsed AFTER the
                    // slot-bearing objects so the seat stamps onto populated
                    // slots (#1069).
                    const json* manager = manager_ace_object(*status);
                    size_t unit_count = 1;
                    if (has_instance_prefix(matched_key)) {
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            raise_surface_locked(Surface::AceProObjects);
                        }
                        unit_count = static_cast<size_t>(parse_instances_then_manager(
                            ace_instance_objects(*status), nullptr, manager));
                    } else {
                        parse_instances_then_manager({}, ace_data, manager);
                    }
                    // The answer names every unit there is.
                    keep_units(unit_count);
                    info_fetched_.store(true);
                    emit_event(EVENT_STATE_CHANGED);

                } else {
                    // BunnyACE/DuckACE path: no get_status(), try REST fallback
                    spdlog::info("[ACE] Klipper filament_hub/ace object has no status data — "
                                 "trying REST bridge fallback (/server/ace/*)");
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (surface_ == Surface::AceProObjects) {
                            surface_ = Surface::AceProBridge;
                        }
                    }
                    keep_units(1);
                    start_rest_fallback();
                }
            });
        },
        [this, token](const MoonrakerError& err) {
            token.defer("AmsBackendAce::on_started_query_err", [this, err]() {
                spdlog::warn("[ACE] Initial filament_hub/ace query failed: {} — "
                             "trying REST fallback",
                             err.message);
                keep_units(1);
                start_rest_fallback();
            });
        });
}

void AmsBackendAce::on_stopping() {
    // on_stopping() is called with mutex_ held — do NOT lock mutex_ here.
    // stop_rest_fallback uses its own rest_stop_mutex_, which is safe.
    stop_rest_fallback();
    op_lifetime_.invalidate();
    ++lane_sync_ask_;
    vendor_push_.reset();
    if (client_) {
        helix::unsubscribe_vendor_state(*client_, kVendorStateHandler);
    }
}

void AmsBackendAce::handle_status(const json& status_obj) {
    if (use_rest_fallback_) {
        // The bridge is the source; a status frame is only the tick that
        // notices the plugin starting or stopping its push, and a print.
        refresh_vendor_push();
        refresh_rest_busy();
        return;
    }

    const json* status = &status_obj;
    const json* manager = manager_ace_object(*status);
    const auto instances = ace_instance_objects(*status);

    // A notify frame carries only the objects that changed: without instance
    // objects the slot-bearing object (when it changed), else any object other
    // than the manager.
    const json* ace_data = nullptr;
    if (instances.empty()) {
        ace_data = select_ace_object(*status, nullptr, /*require_slots=*/true);
        if (!ace_data) {
            ace_data = select_ace_object(*status, nullptr, /*require_slots=*/false, manager);
        }
    }
    if (instances.empty() && !ace_data && !manager) {
        return;
    }

    bool parse_instances = false;
    if (!instances.empty()) {
        // A frame carrying instance objects is the ACEPRO driver. Only one with
        // slots moves the backend onto the object path: a slotless delta on a
        // rig the REST bridge serves must not write the unit the bridge owns.
        const bool carries_slots =
            std::any_of(instances.begin(), instances.end(), [](const auto& instance) {
                return object_carries_slots(*instance.second);
            });
        std::lock_guard<std::mutex> lock(mutex_);
        raise_surface_locked(carries_slots ? Surface::AceProObjects : Surface::AceProBridge);
        parse_instances = shows_each_instance_as_unit();
    }

    if (parse_instances) {
        parse_instances_then_manager(instances, ace_data, manager);
    } else {
        parse_instances_then_manager({}, ace_data, manager);
    }
    emit_event(EVENT_STATE_CHANGED);
}

int AmsBackendAce::parse_instances_then_manager(
    const std::vector<std::pair<int, const json*>>& instances, const json* primary,
    const json* manager) {
    int unit_count = 0;
    for (const auto& [unit, object] : instances) {
        parse_ace_object(*object, unit);
        unit_count = unit + 1;
    }
    if (primary) {
        parse_ace_object(*primary);
    }
    // After the slot-bearing objects, so the seat stamps onto populated slots.
    if (manager) {
        parse_ace_object(*manager);
    }
    return unit_count;
}

// State Queries

AmsSystemInfo AmsBackendAce::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_;
}

// Path Visualization

PathTopology AmsBackendAce::get_topology() const {
    return PathTopology::HUB;
}

bool AmsBackendAce::seat_at_nozzle_locked() const {
    // Caller holds mutex_. A seated tool outranks the sensors: both are still
    // made with filament in the nozzle. Not while the driver swaps it out (the
    // seat stands until the new tool is in), and not while a feed it is
    // retrying keeps target_index on the seated tool short of the toolhead
    // sensor. The sensor ends that, because the driver persists target_index
    // and can leave it set on a tool that is loaded.
    return system_info_.filament_loaded && !driver_action_ &&
           !(path_sensors_seen_ && target_index_ >= 0 && !toolhead_sensor_);
}

bool AmsBackendAce::path_empty_under_seat_locked() const {
    // Caller holds mutex_. A driver that paused on a failed feed keeps the
    // tool it was feeding as current, with nothing on the path to show for it
    // (prestonbrown/helixscreen#1678).
    return seat_loaded_ && !driver_action_ && path_sensors_seen_ && !rdm_sensor_ &&
           !toolhead_sensor_;
}

PathSegment AmsBackendAce::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (seat_at_nozzle_locked()) {
        return PathSegment::NOZZLE;
    }

    // Nothing at the nozzle, so anything the sensors see is a strand in flight.
    if (path_sensors_seen_) {
        if (toolhead_sensor_) {
            return PathSegment::TOOLHEAD;
        }
        if (rdm_sensor_) {
            return PathSegment::OUTPUT;
        }
    }

    return PathSegment::NONE;
}

PathSegment AmsBackendAce::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (system_info_.current_slot == slot_index && seat_at_nozzle_locked()) {
        return PathSegment::NOZZLE;
    }

    const SlotInfo* slot_ptr = slot_info_locked(slot_index);
    if (!slot_ptr) {
        return PathSegment::NONE;
    }
    const SlotInfo& slot = *slot_ptr;
    if (slot.status == SlotStatus::AVAILABLE || slot.status == SlotStatus::LOADED) {
        if (slot_parked_at_hub_locked(slot_index)) {
            // The segment the hub sensor places a strand at in get_filament_segment.
            return PathSegment::OUTPUT;
        }
        return PathSegment::SPOOL;
    }

    return PathSegment::NONE;
}

bool AmsBackendAce::note_park_state_locked(int index, ParkState state) {
    auto it = park_states_.find(index);
    const ParkState before = it == park_states_.end() ? ParkState::Unknown : it->second;
    if (state == ParkState::Unknown) {
        park_states_.erase(index);
    } else {
        park_states_[index] = state;
    }
    return state != before;
}

bool AmsBackendAce::slot_parked_at_hub_locked(int slot_index) const {
    // Caller holds mutex_. Anything the driver is doing, and the seated slot,
    // are placed by the action, the seat and the sensors, never by a remembered
    // park.
    if (driver_action_ || target_index_ >= 0 || system_info_.action != AmsAction::IDLE ||
        system_info_.current_slot == slot_index) {
        return false;
    }
    auto it = park_states_.find(slot_index);
    return it != park_states_.end() && it->second == ParkState::Parked;
}

PathSegment AmsBackendAce::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (system_info_.action == AmsAction::ERROR) {
        return PathSegment::HUB;
    }

    return PathSegment::NONE;
}

// Filament Operations

AmsError AmsBackendAce::do_load_filament(int slot_index) {
    auto err = validate_slot_index(slot_index);
    if (!err.success()) {
        return err;
    }

    std::string gcode;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // The driver's tool number, never a guess: on ACEPRO another unit's tool
        // could carry the number this slot index has.
        const int tool = tool_for_slot_locked(slot_index);
        if (tool < 0) {
            return AmsErrorHelper::invalid_parameter(
                fmt::format("ACE slot {} has no tool from the driver yet", slot_index));
        }
        // With another tool seated the driver retracts it first.
        const bool swaps_seated_tool = seat_loaded_ && system_info_.current_slot >= 0 &&
                                       system_info_.current_slot != slot_index;
        system_info_.action = swaps_seated_tool ? AmsAction::UNLOADING : AmsAction::LOADING;
        own_op_ = AmsAction::LOADING;
        gcode = "ACE_CHANGE_TOOL TOOL=" + std::to_string(tool);
    }
    spdlog::info("[ACE] Loading filament from slot {}", slot_index);
    emit_event(EVENT_STATE_CHANGED);

    auto token = op_lifetime_.token();

    return execute_gcode(
        gcode,
        [this, token, slot_index]() {
            // The base class already runs this on main. A stop since the send
            // invalidated op_lifetime_, and then the answer says nothing.
            if (token.expired()) { // L081_OK: AmsSubscriptionBackend runs this on main
                return;
            }
            spdlog::info("[ACE] Load slot {} gcode completed", slot_index);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                end_own_op_locked();

                // Where firmware states the seat itself, the ack is only
                // "the command was accepted" and the seat waits for the
                // driver to confirm it moved.
                if (!manager_states_seat_) {
                    seat_from_local_index_locked(slot_index);

                    // Same derivation the parse paths use, so the next
                    // status frame re-applies this stamp instead of
                    // erasing it.
                    apply_seated_slot_stamp_locked();
                }
            }
            PostOpCooldownManager::instance().schedule();
            emit_event(EVENT_STATE_CHANGED);
        },
        own_op_unanswered(),
        /*silent=*/false);
}

AmsError AmsBackendAce::do_unload_filament(int /*slot_index*/) {
    spdlog::info("[ACE] Unloading filament");

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::UNLOADING;
        own_op_ = AmsAction::UNLOADING;
    }
    emit_event(EVENT_STATE_CHANGED);

    std::string gcode = "ACE_CHANGE_TOOL TOOL=-1";
    auto token = op_lifetime_.token();

    return execute_gcode(
        gcode,
        [this, token]() {
            // The base class already runs this on main. A stop since the send
            // invalidated op_lifetime_, and then the answer says nothing.
            if (token.expired()) { // L081_OK: AmsSubscriptionBackend runs this on main
                return;
            }
            spdlog::info("[ACE] Unload gcode completed");
            {
                std::lock_guard<std::mutex> lock(mutex_);
                end_own_op_locked();

                // Symmetric with the load path: a driver that states the
                // seat also clears it, and an unload it declined would
                // otherwise read as an empty toolhead.
                if (!manager_states_seat_) {
                    seat_from_local_index_locked(-1);

                    // Releases the stamp back to the status the parse
                    // wrote, rather than assuming AVAILABLE for a slot
                    // firmware may have called EMPTY.
                    apply_seated_slot_stamp_locked();
                }
            }
            PostOpCooldownManager::instance().schedule();
            emit_event(EVENT_STATE_CHANGED);
        },
        own_op_unanswered(),
        /*silent=*/false);
}

AmsError AmsBackendAce::do_select_slot(int slot_index) {
    return do_load_filament(slot_index);
}

AmsError AmsBackendAce::do_change_tool(int tool_number) {
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        slot = slot_for_tool_locked(tool_number);
    }
    // A tool no slot carries gives slot -1, which the load refuses.
    return do_load_filament(slot);
}

// Recovery Operations

bool AmsBackendAce::reset_available() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !native_hub_;
}

AmsError AmsBackendAce::recover() {
    if (!recover_available()) {
        return AmsErrorHelper::not_supported("ACE_RECOVER on native GoKlipper");
    }
    // Started is the whole gate: a stuck operation is what recovery is for,
    // so a busy system must still reach ACE_RECOVER.
    if (!running_) {
        return AmsErrorHelper::not_connected(std::string(backend_log_tag()) +
                                             " backend not started");
    }
    spdlog::info("[ACE] Attempting recovery");
    return execute_gcode("ACE_RECOVER");
}

AmsError AmsBackendAce::reset() {
    if (!reset_available()) {
        return AmsErrorHelper::not_supported("ACE_RESET on native GoKlipper");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError precondition = check_preconditions(); !precondition) {
            return precondition;
        }
    }
    spdlog::info("[ACE] Resetting");
    return execute_gcode("ACE_RESET");
}

void AmsBackendAce::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_index_ = -1;
        toolchange_in_progress_.reset();
        driver_action_ = false;
        swap_hub_cleared_ = false;
        system_info_.pending_target_slot = -1;
    }
    AmsSubscriptionBackend::on_klipper_restarted();
}

void AmsBackendAce::on_klippy_ready() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (discovered_instances_.empty()) {
            return;
        }
        remember_own_records_locked();
    }
    ask_lane_sync();
}

void AmsBackendAce::on_klippy_not_ready() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!discovered_instances_.empty()) {
        remember_own_records_locked();
    }
}

void AmsBackendAce::remember_own_records_locked() {
    if (!override_store_ || override_store_->holds_extras_only()) {
        return;
    }
    for (const auto& [slot, record] : overrides_) {
        const json* wire = lane_record_wire(slot);
        if (wire != nullptr && helix::ams::written_by_helixscreen(*wire)) {
            records_before_restart_.insert_or_assign(slot,
                                                     helix::ams::LaneDataRecord{record, *wire});
        }
    }
}

void AmsBackendAce::configure_lane_record_store_locked(
    helix::ams::FilamentSlotOverrideStore& store) {
    store.set_extras_fields(private_extras_fields());
}

helix::ams::ExtrasFields AmsBackendAce::private_extras_fields() {
    // The driver's inventory holds color, material and temperature only.
    helix::ams::ExtrasFields fields;
    fields.remaining_weight = true;
    fields.spoolman_link = true;
    return fields;
}

void AmsBackendAce::ask_lane_sync() {
    if (!client_ || !api_) {
        return;
    }
    const uint64_t ask = ++lane_sync_ask_;
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", json_util::configfile_params({"settings"}),
        [this, token, ask](const json& response) {
            const json* settings =
                json_util::find_path(response, "result", "status", "configfile", "settings");
            std::optional<std::string> ns;
            if (settings != nullptr) {
                ns = helix::ace::driver_writes_lane_data(*settings)
                         ? kOverrideNamespace
                         : helix::ams::kLaneDataNamespace;
            }
            token.defer("AmsBackendAce::lane_sync_answer", [this, ask, ns]() {
                if (ask != lane_sync_ask_) {
                    return;
                }
                if (ns) {
                    keep_lane_records_in(*ns);
                } else {
                    retry_lane_sync();
                }
            });
        },
        [this, token, ask](const MoonrakerError& err) {
            token.defer("AmsBackendAce::lane_sync_unanswered", [this, ask, err]() {
                if (ask == lane_sync_ask_) {
                    spdlog::info("[ACE] The driver's config was not read ({}); asking again",
                                 err.message);
                    retry_lane_sync();
                }
            });
        });
}

void AmsBackendAce::retry_lane_sync() {
    if (!lv_is_initialized()) {
        return;
    }
    helix::run_after_ms(kLaneSyncRetryMs,
                        [this, token = lifetime_.token(), ask = lane_sync_ask_]() {
                            token.defer("AmsBackendAce::lane_sync_retry", [this, ask]() {
                                if (ask == lane_sync_ask_) {
                                    ask_lane_sync();
                                }
                            });
                        });
}

void AmsBackendAce::keep_lane_records_in(const std::string& ns) {
    if (lane_move_out_) {
        return; // its end asks again
    }
    const bool is_private = ns != helix::ams::kLaneDataNamespace;
    helix::ams::LaneRecordMove move;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (override_store_ && override_store_->namespace_name() == ns) {
            records_before_restart_.clear();
            return;
        }
        // Closed, so nothing of ours lands in the namespace being left.
        override_store_.reset();
        lane_records_homeless_ = true;
        move.bypass_index = static_cast<int>(discovered_instances_.size()) * kSlotsPerUnit;
    }
    move.backend_id = "ace";
    move.to = ns;
    move.from = is_private ? helix::ams::kLaneDataNamespace : kOverrideNamespace;
    move.fields = private_extras_fields();
    move.remembered = records_before_restart_;
    lane_move_out_ = true;
    helix::ams::bring_lane_records(
        api_, std::move(move), lifetime_.token(),
        [this, ns, is_private, ask = lane_sync_ask_](bool there) {
            lane_move_out_ = false;
            if (!is_running()) {
                return;
            }
            if (ask != lane_sync_ask_) {
                ask_lane_sync();
                return;
            }
            if (!there) {
                retry_lane_sync();
                return;
            }
            spdlog::info("[ACE] Lane records: {}", is_private
                                                       ? "the driver writes lane_data; ours are "
                                                         "kept privately"
                                                       : "HelixScreen writes lane_data");
            records_before_restart_.clear();
            std::vector<int> held;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (const auto& entry : overrides_) {
                    held.push_back(entry.first);
                }
            }
            for (const int slot : held) {
                helix::ams::drop_lane_source(lane_id(slot), helix::ams::ObservationSource::Record);
            }
            lane_records_homeless_ = false;
            open_lane_record_store("ace", ns);
        });
}

AmsError AmsBackendAce::do_cancel() {
    // See can_cancel_operation(): the running operation keeps its state and
    // ends with its own answer.
    return AmsErrorHelper::busy("ACE_CHANGE_TOOL");
}

// Configuration

namespace {

/// Parse passes an insert whose tag read has not landed stays pending before
/// the no-read fallback verdict runs. The REST poll brings every bay through
/// the parse each kPollIntervalMs, so this bounds the wait on that path; the
/// WebSocket path is change-driven, where a read that never lands can leave
/// the insert pending until the next frame of any kind arrives - harmless,
/// since a late verdict is still judged against the occupant that was in the
/// bay when the spool went in.
constexpr int kAcePendingReadParsePasses = 8;

/// Put @p info's filament fields on @p slot so get_slot_info returns them at
/// once: identity (the catalog product included, or the editor snaps back to a
/// different variant), multi-colour and temperatures.
void write_filament_fields(SlotInfo& slot, const SlotInfo& info) {
    slot.assign_filament_fields(info);
}

/// Why the ACEPRO inventory cannot hold @p material, or nullopt when it can.
/// The driver saves its inventory through Klipper's SAVE_VARIABLE, whose
/// ConfigParser raises on a `%` and takes Klipper into shutdown. Driver releases
/// before Kobra-S1/ACEPRO d9b927b1 put the inventory's JSON inside single quotes
/// on that line unescaped, so an apostrophe ends the value early: the save fails,
/// or literal_eval raises a SyntaxError Klipper also shuts down on. A control
/// character belongs in no material name. UTF-8 and other printable text pass.
std::optional<AmsError> ace_material_refusal(const std::string& material, int slot_index) {
    for (const char c : material) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '\'') {
            return AmsError(
                AmsResult::WRONG_STATE,
                fmt::format("ACE_SET_SLOT cannot carry an apostrophe (material '{}')", material),
                lv_tr("the ACE can't store an apostrophe in a material name"), "", slot_index);
        }
        if (c == '%') {
            return AmsError(AmsResult::WRONG_STATE,
                            fmt::format("ACE_SET_SLOT cannot carry '%' (material '{}')", material),
                            lv_tr("the ACE can't store '%' in a material name"), "", slot_index);
        }
        if (byte < 0x20 || byte == 0x7F) {
            return AmsError(AmsResult::WRONG_STATE,
                            fmt::format("ACE_SET_SLOT cannot carry control character 0x{:02X} "
                                        "(material '{}')",
                                        byte, material),
                            lv_tr("the ACE can't store control characters in a material name"), "",
                            slot_index);
        }
    }
    return std::nullopt;
}

/// Whether the hub's material name @p now is another spool's than @p before:
/// another polymer (ASA for ABS), filler (PLA-CF) or finish (Matte for Silk).
/// A plain name says less than a finish or a rating of it, not something else.
bool names_another_material(const std::string& before, const std::string& now) {
    using helix::text_io::equals_ignore_case;
    const std::string family = filament::display_family(before);
    if (!equals_ignore_case(family, filament::display_family(now)) ||
        !filament::grades_match(before, now)) {
        return true;
    }
    const std::string was = filament::variant_label(before, family);
    const std::string is = filament::variant_label(now, family);
    const std::string plain = filament::variant_label(family, family);
    return !equals_ignore_case(was, is) && was != plain && is != plain;
}

/// The look of a slot nobody has said the filament of: no material, and the
/// color that stands for none (is_declarable_color()).
void show_no_filament_identity(SlotInfo& slot) {
    slot.material.clear();
    slot.color_rgb = kAmsDefaultSlotColor;
}

} // namespace

void AmsBackendAce::forget_user_temps_locked(int slot_index) {
    if (slot_index >= 0 && static_cast<size_t>(slot_index) < user_temps_.size()) {
        user_temps_[static_cast<size_t>(slot_index)] = false;
    }
}

void AmsBackendAce::apply_hub_temps_locked(int slot_index, SlotInfo& slot,
                                           const helix::ace::SlotDelta& entry) const {
    // No lane record carries temperatures and the stored record keeps one for
    // every edit, the hub's own included, so only an edit that moved them this
    // session marks them the user's.
    if (slot_index >= 0 && static_cast<size_t>(slot_index) < user_temps_.size() &&
        user_temps_[static_cast<size_t>(slot_index)]) {
        return;
    }
    // The ACEPRO driver keeps one temperature per slot, `temp`.
    const int temp = entry.temp.value_or(0);
    slot.nozzle_temp_min = entry.temp_min.value_or(temp > 0 ? temp : slot.nozzle_temp_min);
    slot.nozzle_temp_max = entry.temp_max.value_or(temp > 0 ? temp : slot.nozzle_temp_max);
}

void AmsBackendAce::note_tag_frame_locked(int slot_index, const helix::ace::SlotDelta& entry,
                                          std::optional<bool> present) {
    const helix::ace::TagRead tag_read = entry.tag_read;
    if (slot_index < 0) {
        return;
    }
    const auto idx = static_cast<size_t>(slot_index);
    if (tag_readings_.size() <= idx) {
        tag_readings_.resize(idx + 1);
    }
    if (present.has_value() && !*present) {
        edited_over_tag_.erase(slot_index);
    }
    // An emptied bay holds no spool to have a tag, and a finished read that
    // found none, or a frame stating the hub's memory instead of a read, ends
    // the last one. A read not finished yet leaves it standing.
    if ((present.has_value() && !*present) || tag_read == helix::ace::TagRead::NoTag ||
        tag_read == helix::ace::TagRead::Memory) {
        tag_readings_[idx].reset();
        return;
    }
    if (tag_read != helix::ace::TagRead::Identified) {
        return;
    }
    helix::ams::TagReading reading;
    reading.material = entry.material;
    if (entry.color && helix::ams::is_declarable_color(*entry.color)) {
        reading.color_rgb = entry.color;
    }
    const int temp_min = entry.temp_min.value_or(0);
    const int temp_max = entry.temp_max.value_or(0);
    if (temp_min > 0) {
        reading.nozzle_temp_min = temp_min;
    }
    if (temp_max > 0) {
        reading.nozzle_temp_max = temp_max;
    }
    if (reading.empty()) {
        tag_readings_[idx].reset();
    } else {
        // The edit can precede the read that states the tag's material.
        if (const auto edited = edited_over_tag_.find(slot_index);
            edited != edited_over_tag_.end() && edited->second.empty()) {
            edited->second = reading.material.value_or("");
        }
        tag_readings_[idx] = std::move(reading);
    }
}

std::optional<helix::ams::TagReading> AmsBackendAce::tag_reading(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || static_cast<size_t>(slot_index) >= tag_readings_.size()) {
        return std::nullopt;
    }
    return tag_readings_[static_cast<size_t>(slot_index)];
}

std::string AmsBackendAce::set_slot_gcode(int slot_index, const SlotInfo& info) const {
    // ACE_SET_SLOT takes the whole inventory entry: COLOR=R,G,B, MATERIAL= and
    // TEMP=1..300 are all required, or EMPTY=1 for a slot with none.
    if (info.material.empty() && !helix::ams::is_declarable_color(info.color_rgb)) {
        return slot_command("ACE_SET_SLOT", slot_index) + " EMPTY=1";
    }
    helix::ams::FilamentSlotOverride temps;
    temps.material = info.material;
    helix::ams::populate_temps_from_slot_info(temps, info);
    const int nozzle = helix::ams::resolved_temps(temps).nozzle_temp;
    if (info.material.empty() || nozzle <= 0 || nozzle > 300 ||
        ace_material_refusal(info.material, slot_index)) {
        return {};
    }
    // The driver requires a color and stores whatever it is given, so an edit
    // naming none keeps the one the inventory holds. An entry with no material
    // holds only the driver's default black: there the "no color" gray goes
    // out, which reads back as no color.
    uint32_t rgb = info.color_rgb;
    if (!helix::ams::is_declarable_color(rgb)) {
        const auto held = helix::ams::lane_sources(lane_id(slot_index)).firmware;
        const bool stated = held && held->color_rgb && !held->material.value_or("").empty();
        rgb = stated ? *held->color_rgb : kAmsDefaultSlotColor;
    }
    return slot_command("ACE_SET_SLOT", slot_index) +
           fmt::format(" COLOR={},{},{} MATERIAL={} TEMP={}", (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF,
                       rgb & 0xFF, IMoonrakerAPI::quoted_gcode_param_value(info.material), nozzle);
}

void AmsBackendAce::apply_edit_to_slot(int slot_index, const SlotInfo& info) {
    std::lock_guard<std::mutex> lock(mutex_);
    SlotInfo* slot = mutable_slot_locked(slot_index);
    if (!slot) {
        return;
    }
    // The hub states its own temperatures on the REST bridge, and the record
    // keeps one for every edit, so only an edit that moved them marks them the
    // user's (apply_hub_temps_locked).
    if (info.nozzle_temp_min != slot->nozzle_temp_min ||
        info.nozzle_temp_max != slot->nozzle_temp_max) {
        const auto idx = static_cast<size_t>(slot_index);
        if (user_temps_.size() <= idx) {
            user_temps_.resize(idx + 1, false);
        }
        user_temps_[idx] = true;
    }
    write_filament_fields(*slot, info);
}

AmsError AmsBackendAce::apply_user_edit(int slot_index, const SlotInfo& info) {
    bool hub_stores_edits = false;
    bool names_spool = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SlotInfo* slot = mutable_slot_locked(slot_index);
        if (!slot) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                highest_slot_index(system_info_));
        }
        names_spool =
            slot->material != info.material || !(spool_link_of(*slot) == spool_link_of(info));
        hub_stores_edits = names_unit_in_commands();
        if (hub_stores_edits) {
            const auto idx = static_cast<size_t>(slot_index);
            if (idx < tag_readings_.size() && tag_readings_[idx]) {
                edited_over_tag_.try_emplace(slot_index, tag_readings_[idx]->material.value_or(""));
            }
            // The write names the slot's INSTANCE=: a slot no reported unit
            // holds, or one on a gap in the chain, has no instance to answer.
            const AmsUnit* unit = system_info_.get_unit_for_slot(slot_index);
            if (unit == nullptr || !unit_addressable_locked(unit->unit_index)) {
                return AmsError(AmsResult::WRONG_STATE, "No ACE instance for that slot",
                                lv_tr("It has not reported its slots yet. Try again in a moment."),
                                "", slot_index);
            }
        }
    }

    // The ACEPRO driver keeps each slot's colour, material and temperature in
    // its inventory, so the edit goes there and the lane waits for the hub to
    // restate it. Other drivers hold no write: the lane record is the edit.
    if (hub_stores_edits) {
        if (auto refusal = ace_material_refusal(info.material, slot_index)) {
            spdlog::warn("[ACE] {}", refusal->technical_msg);
            return *refusal;
        }
        const std::string gcode = set_slot_gcode(slot_index, info);
        if (gcode.empty()) {
            return AmsError(AmsResult::WRONG_STATE,
                            fmt::format("ACE_SET_SLOT needs a material and a nozzle temperature "
                                        "(material '{}')",
                                        info.material),
                            lv_tr("the ACE needs a material and its nozzle temperature"), "",
                            slot_index);
        }
        // The record is saved once the driver has run the write: one it
        // rejects saves nothing.
        auto record = record_once_written(slot_index, info);
        auto on_written = [this, slot_index, info, record, names_spool]() {
            apply_edit_to_slot(slot_index, info);
            {
                // The inventory holds the edit now; its next frame says so.
                std::lock_guard<std::mutex> lock(mutex_);
                if (const auto it = hub_readings_.find(slot_index); it != hub_readings_.end()) {
                    it->second.material = info.material;
                }
                describe_hub_material_locked(slot_index, names_spool);
            }
            record();
        };
        return execute_gcode(gcode, on_written, withdraw_edit_if_rejected(slot_index),
                             /*silent=*/false);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        describe_hub_material_locked(slot_index, names_spool);
        persist_user_record_locked(slot_index, info);
    }
    apply_edit_to_slot(slot_index, info);
    spdlog::info("[ACE] Updated slot {} info: {} {}", slot_index, info.material, info.color_name);
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

SlotInfo* AmsBackendAce::identity_slot_locked(int slot_index) {
    return mutable_slot_locked(slot_index);
}

AmsError AmsBackendAce::can_set_tool_mapping(int /*tool_number*/, int /*slot_index*/) const {
    return AmsErrorHelper::not_supported("Tool mapping");
}

std::vector<int> AmsBackendAce::get_tool_mapping() const {
    return {};
}

helix::FirmwareRouting AmsBackendAce::firmware_default_routing() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // With no slot naming a tool the table stays empty: tools numbered by slot.
    int highest_tool = -1;
    for (const auto& unit : system_info_.units) {
        if (unit.absent) {
            continue;
        }
        for (const auto& slot : unit.slots) {
            highest_tool = std::max(highest_tool, slot.mapped_tool);
        }
    }
    std::vector<int> table(static_cast<size_t>(highest_tool + 1), -1);
    for (int tool = 0; tool <= highest_tool; ++tool) {
        table[static_cast<size_t>(tool)] = slot_for_tool_locked(tool);
    }
    return helix::FirmwareRouting::from_table(std::move(table));
}

// Bypass Mode (not supported)

void AmsBackendAce::set_discovery(const helix::PrinterDiscovery& discovery) {
    const helix::BypassMacros detected =
        helix::detect_bypass_macros(discovery, kConventionalBypass);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bypass_detected_ = detected;
        bypass_macro_options_ = helix::bypass_macro_options(discovery);
    }
    set_bypass_macros(resolve_with_stored_bypass_choices(detected));
    std::lock_guard<std::mutex> lock(mutex_);
    native_hub_ = false;
    discovered_instances_.clear();
    for (const auto& name : discovery.ace_object_names()) {
        if (name == "filament_hub") {
            native_hub_ = true;
        }
        if (has_instance_prefix(name)) {
            discovered_instances_.push_back(name);
        }
    }
}

void AmsBackendAce::set_bypass_macros(helix::BypassMacros macros) {
    std::lock_guard<std::mutex> lock(mutex_);
    bypass_on_macro_ = std::move(macros.on);
    bypass_off_macro_ = std::move(macros.off);
    if (ace_pro_enabled_seen_) {
        system_info_.supports_bypass = !bypass_on_macro_.empty() && !bypass_off_macro_.empty();
    }
}

AmsError AmsBackendAce::enable_bypass() {
    std::string gcode;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (AmsError precondition = check_preconditions(); !precondition) {
            return precondition;
        }
        // Checked before the availability predicate, which folds in a user
        // override that can force the controls on. That override cannot supply
        // a macro, and without one there is nothing to send.
        if (bypass_on_macro_.empty()) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This system does not support bypass mode"), "");
        }
        if (!helix::bypass_available_for(system_info_)) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This system does not support bypass mode"), "");
        }
        // The macro refuses a seated tool itself, but execute_gcode is
        // fire-and-forget and reports success before Klipper answers, so a
        // refusal there would reach the user as a toast contradicting a success
        // already shown.
        if (seat_loaded_) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is still loaded. Unload it before enabling bypass."),
                            "");
        }
        gcode = bypass_on_macro_;
    }

    spdlog::info("[ACE] Enabling bypass mode");
    return execute_gcode(gcode);
}

AmsError AmsBackendAce::disable_bypass() {
    std::string gcode;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (AmsError precondition = check_preconditions(); !precondition) {
            return precondition;
        }
        if (bypass_off_macro_.empty()) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This system does not support bypass mode"), "");
        }
        if (!helix::bypass_available_for(system_info_)) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This system does not support bypass mode"), "");
        }
        gcode = bypass_off_macro_;
    }

    spdlog::info("[ACE] Disabling bypass mode");
    return execute_gcode(gcode);
}

bool AmsBackendAce::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Only the ACE path being switched off means a hand-fed spool. A rig that
    // never publishes the switch is not bypassing, it simply has no switch.
    return ace_pro_enabled_seen_ && !ace_pro_enabled_;
}

// Dryer Control

int AmsBackendAce::ace_instance_for_unit_locked(int unit) const {
    // Caller holds mutex_.
    return shows_each_instance_as_unit() ? unit : rest_instance_;
}

bool AmsBackendAce::unit_addressable_locked(int unit) const {
    // Caller holds mutex_. A gap in the instance chain answers to no INSTANCE=.
    return unit >= 0 && static_cast<size_t>(unit) < system_info_.units.size() &&
           !system_info_.units[static_cast<size_t>(unit)].absent;
}

std::optional<std::string> AmsBackendAce::dryer_instance_argument(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!names_unit_in_commands()) {
        return std::string{}; // single-hub drivers dry their one unit
    }
    if (!unit_addressable_locked(unit)) {
        return std::nullopt;
    }
    return " INSTANCE=" + std::to_string(ace_instance_for_unit_locked(unit));
}

AmsBackendAce::UnitState& AmsBackendAce::unit_state_locked(int unit) {
    const auto index = static_cast<size_t>(std::max(unit, 0));
    if (unit_states_.size() <= index) {
        unit_states_.resize(index + 1);
    }
    return unit_states_[index];
}

DryerInfo& AmsBackendAce::dryer_locked(int unit) {
    return unit_state_locked(unit).dryer;
}

DryerInfo AmsBackendAce::get_dryer_info(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (unit >= 0 && static_cast<size_t>(unit) < unit_states_.size()) {
        return unit_states_[static_cast<size_t>(unit)].dryer;
    }
    return helix::ace::ace_pro_dryer_info();
}

AmsError AmsBackendAce::start_drying(float temp_c, int duration_min, int /*fan_pct*/, int unit) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError precondition = check_preconditions(); !precondition) {
            return precondition;
        }
    }
    const auto instance = dryer_instance_argument(unit);
    if (!instance) {
        return AmsErrorHelper::invalid_parameter(fmt::format("no ACE unit {}", unit));
    }
    const DryerInfo dryer = get_dryer_info(unit);
    const auto limits = DryerLimits::of(dryer);
    const auto verdict = classify_dryer_request(limits, temp_c, duration_min);
    if (!verdict.accepted()) {
        return dryer_refusal_error(verdict, limits);
    }
    spdlog::info("[ACE] Starting drying on unit {}: {}°C for {} minutes", unit, temp_c,
                 duration_min);
    return execute_gcode(fmt::format("ACE_START_DRYING{} TEMP={} DURATION={}", *instance,
                                     static_cast<int>(temp_c), duration_min));
}

AmsError AmsBackendAce::stop_drying(int unit) {
    const auto instance = dryer_instance_argument(unit);
    if (!instance) {
        return AmsErrorHelper::invalid_parameter(fmt::format("no ACE unit {}", unit));
    }
    spdlog::info("[ACE] Stopping drying on unit {}", unit);
    return execute_gcode("ACE_STOP_DRYING" + *instance);
}

AmsError AmsBackendAce::update_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    return restart_drying(*this, temp_c, duration_min, fan_pct, unit);
}

// Combined ACE Object Parsing (WebSocket subscription path)

void AmsBackendAce::keep_units(size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.units.size() > count) {
        system_info_.units.resize(count);
    }
    if (unit_states_.size() > count) {
        unit_states_.resize(count);
    }
    (void)index_units_locked();
    hub_readings_.erase(hub_readings_.lower_bound(system_info_.total_slots), hub_readings_.end());
    publish_tool_map_locked();
    apply_unit_identities_locked();
    if (system_info_.current_slot >= system_info_.total_slots) {
        // The seat named a slot on a unit that is gone: state the tool alone.
        system_info_.current_slot = -1;
    }
    apply_seated_slot_stamp_locked();
}

helix::SharedCallback<void(const MoonrakerError&)> AmsBackendAce::own_op_unanswered() {
    // The optimistic action has to be unwound, or the sidebar waits on a
    // transition that never starts.
    const auto end_op = [this, token = op_lifetime_.token()] {
        token.defer("AmsBackendAce::own_op_unanswered", [this]() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                end_own_op_locked();
            }
            emit_event(EVENT_STATE_CHANGED);
        });
    };
    return [this, end_op](const MoonrakerError& err) {
        if (!err.command_may_still_run()) {
            end_op();
            return;
        }
        // The driver's frames say which slot is seated; the end of the script
        // only says the nozzle is no longer needed hot.
        wait_out_script(
            [end_op]() {
                end_op();
                PostOpCooldownManager::instance().schedule();
            },
            [end_op](const MoonrakerError&) { end_op(); });
    };
}

void AmsBackendAce::end_own_op_locked() {
    // Caller holds mutex_. Only the motion this backend set ends with its
    // command: an ERROR a unit reported meanwhile stands.
    if (system_info_.action == AmsAction::LOADING || system_info_.action == AmsAction::UNLOADING) {
        system_info_.action = AmsAction::IDLE;
    }
    own_op_ = AmsAction::IDLE;
}

SlotInfo* AmsBackendAce::mutable_slot_locked(int slot_index) {
    // Caller holds mutex_. Walks each unit's slots as stored, not its
    // slot_count: a stale count must never hide a slot that writes reach.
    if (slot_index < 0) {
        return nullptr;
    }
    int remaining = slot_index;
    for (auto& unit : system_info_.units) {
        const int stored = static_cast<int>(unit.slots.size());
        if (remaining < stored) {
            return &unit.slots[static_cast<size_t>(remaining)];
        }
        remaining -= stored;
    }
    return nullptr;
}

AmsUnit& AmsBackendAce::unit_locked(int unit) {
    // Caller holds mutex_.
    const auto wanted = static_cast<size_t>(std::max(unit, 0));
    while (system_info_.units.size() <= wanted) {
        AmsUnit created;
        created.unit_index = static_cast<int>(system_info_.units.size());
        created.name = kDefaultProductName;
        if (created.unit_index == static_cast<int>(wanted)) {
            created.connected = true;
        } else {
            // Holds the places before a unit that reported first.
            created.connected = false;
            created.slots.resize(static_cast<size_t>(kSlotsPerUnit));
        }
        if (path_sensors_seen_) {
            // The manager states sensors only when they change, so a late unit
            // takes the readings in hand.
            stamp_path_sensors_locked(created);
        }
        system_info_.units.push_back(std::move(created));
    }
    return system_info_.units[wanted];
}

bool AmsBackendAce::index_units_locked() {
    // Caller holds mutex_.
    bool moved = false;
    int next = 0;
    for (auto& unit : system_info_.units) {
        if (unit.slot_count > 0 && unit.first_slot_global_index != next) {
            moved = true;
        }
        unit.first_slot_global_index = next;
        unit.slot_count = static_cast<int>(unit.slots.size());
        for (int i = 0; i < unit.slot_count; ++i) {
            SlotInfo& slot = unit.slots[static_cast<size_t>(i)];
            slot.slot_index = i;
            slot.global_index = next + i;
        }
        next += unit.slot_count;
    }
    system_info_.total_slots = next;
    return moved;
}

void AmsBackendAce::publish_tool_map_locked() {
    // Caller holds mutex_.
    const bool any_tool =
        std::any_of(system_info_.units.begin(), system_info_.units.end(), [](const AmsUnit& unit) {
            return std::any_of(unit.slots.begin(), unit.slots.end(),
                               [](const SlotInfo& slot) { return slot.mapped_tool >= 0; });
        });
    if (any_tool) {
        helix::printer::sync_tool_map_from_slots(system_info_);
    } else {
        system_info_.tool_to_slot_map.clear();
    }
}

void AmsBackendAce::apply_unit_identities_locked() {
    // Caller holds mutex_.
    std::map<std::string, int> numbered; // per product name, the units named so far
    bool cleared_tool = false;
    for (size_t i = 0; i < system_info_.units.size(); ++i) {
        AmsUnit& unit = system_info_.units[i];
        static const UnitState kUnreported;
        const UnitState& identity = i < unit_states_.size() ? unit_states_[i] : kUnreported;
        if (!identity.model.empty()) {
            unit.name = identity.model;
        }
        unit.firmware_version = identity.firmware;
        // A unit no instance object has reported is a gap in the chain.
        unit.absent = shows_each_instance_as_unit() && !identity.reported;
        if (unit.absent) {
            for (auto& slot : unit.slots) {
                hub_readings_.erase(slot.global_index);
                if (slot.mapped_tool >= 0) {
                    slot.mapped_tool = -1; // a gap names no tool
                    cleared_tool = true;
                }
            }
        }
        if (!shows_each_instance_as_unit() || unit.absent) {
            unit.display_name.clear();
            continue;
        }
        const std::string base = ace_unit_short_name(identity.protocol);
        const int number = ++numbered[base];
        unit.display_name = number == 1 ? base : fmt::format("{} #{}", base, number);
    }
    if (cleared_tool) {
        publish_tool_map_locked();
    }
}

void AmsBackendAce::set_unit_action_locked(int unit, AmsAction action) {
    // Caller holds mutex_.
    unit_state_locked(unit).action = action;
    const auto busy = std::find_if(unit_states_.begin(), unit_states_.end(),
                                   [](const UnitState& u) { return u.action != AmsAction::IDLE; });
    const AmsAction resolved = busy == unit_states_.end() ? AmsAction::IDLE : busy->action;
    const bool own_motion_shown =
        system_info_.action == AmsAction::LOADING || system_info_.action == AmsAction::UNLOADING;
    // A load or unload sent from here ends with its own ack: a unit reading
    // "busy" or "ready" while the driver feeds must not end it.
    if (own_op_ != AmsAction::IDLE && own_motion_shown && resolved == AmsAction::IDLE) {
        return;
    }
    system_info_.action = resolved;
}

int AmsBackendAce::slot_for_tool_locked(int tool) const {
    // Caller holds mutex_.
    if (tool < 0) {
        return -1;
    }
    bool any_tool_named = false;
    for (const auto& unit : system_info_.units) {
        if (unit.absent) {
            continue;
        }
        for (const auto& slot : unit.slots) {
            any_tool_named = any_tool_named || slot.mapped_tool >= 0;
            if (slot.mapped_tool == tool) {
                return slot.global_index;
            }
        }
    }
    if (any_tool_named) {
        return -1; // the driver numbers tools, and none of them is this one
    }
    // Drivers that publish no tool numbers number tools by slot.
    return tool < system_info_.total_slots ? tool : -1;
}

int AmsBackendAce::tool_for_slot_locked(int slot_index) const {
    // Caller holds mutex_.
    if (const SlotInfo* slot = slot_info_locked(slot_index); slot && slot->mapped_tool >= 0) {
        return slot->mapped_tool;
    }
    // The ACEPRO driver must name the tool: slot order need not equal tool order.
    return shows_each_instance_as_unit() ? -1 : slot_index;
}

bool AmsBackendAce::seat_from_tool_locked(int tool) {
    // Caller holds mutex_.
    if (tool < 0) {
        return seat_from_local_index_locked(-1);
    }
    const int prev_slot = system_info_.current_slot;
    const int prev_tool = system_info_.current_tool;
    const bool prev_loaded = seat_loaded_;

    // A slot of -1 is a tool whose unit has not reported yet: the tool is
    // stated, no slot is marked.
    seat_loaded_ = true;
    system_info_.current_tool = tool;
    system_info_.current_slot = slot_for_tool_locked(tool);

    return system_info_.current_slot != prev_slot || system_info_.current_tool != prev_tool ||
           seat_loaded_ != prev_loaded;
}

std::vector<std::pair<int, const json*>> AmsBackendAce::ace_instance_objects(const json& status) {
    std::vector<std::pair<int, const json*>> instances;
    if (!status.is_object()) {
        return instances;
    }
    constexpr std::string_view kPrefix = helix::ace::kInstanceObjectPrefix;
    for (auto it = status.begin(); it != status.end(); ++it) {
        const std::string_view key = it.key();
        if (!has_instance_prefix(key)) {
            continue;
        }
        const auto number = helix::text_io::parse_leading<int>(key.substr(kPrefix.size()));
        if (!it.value().is_object() || it.value().empty() || !number || *number < 0 ||
            *number >= kMaxUnits) {
            spdlog::debug("[ACE] Ignoring '{}': not an ACE instance this backend shows", key);
            continue;
        }
        instances.emplace_back(*number, &it.value());
    }
    std::sort(instances.begin(), instances.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return instances;
}

void AmsBackendAce::clear_seated_slot_stamp_locked() {
    // Caller holds mutex_.
    if (seated_stamp_slot_ < 0) {
        return;
    }

    SlotInfo* slot = mutable_slot_locked(seated_stamp_slot_);
    // A resized/rebuilt slot vector has already written firmware truth here,
    // so the saved status is stale — only restore over a stamp still visible.
    if (slot != nullptr && slot->status == SlotStatus::LOADED) {
        slot->status = seated_stamp_prev_;
    }

    seated_stamp_slot_ = -1;
    seated_stamp_prev_ = SlotStatus::UNKNOWN;
}

bool AmsBackendAce::apply_seated_slot_stamp_locked() {
    // Caller holds mutex_.
    clear_seated_slot_stamp_locked();

    const bool prev_loaded = system_info_.filament_loaded;
    system_info_.filament_loaded = seat_loaded_ && !path_empty_under_seat_locked();
    const bool changed = system_info_.filament_loaded != prev_loaded;

    if (!system_info_.filament_loaded || system_info_.current_slot < 0) {
        return changed;
    }

    SlotInfo* slot = mutable_slot_locked(system_info_.current_slot);
    if (slot == nullptr) {
        return changed;
    }

    seated_stamp_slot_ = system_info_.current_slot;
    seated_stamp_prev_ = slot->status;
    slot->status = SlotStatus::LOADED;
    return changed;
}

void AmsBackendAce::apply_path_sensors_locked(const helix::ace::PathSensors& sensors) {
    // Caller holds mutex_.
    if (!sensors.stated()) {
        return;
    }
    if (sensors.rdm) {
        rdm_sensor_ = *sensors.rdm;
    }
    if (sensors.toolhead) {
        toolhead_sensor_ = *sensors.toolhead;
    }
    path_sensors_seen_ = true;
    for (auto& unit : system_info_.units) {
        stamp_path_sensors_locked(unit);
    }
}

void AmsBackendAce::stamp_path_sensors_locked(AmsUnit& unit) const {
    // Every unit feeds the printer's one hub.
    unit.has_hub_sensor = true;
    unit.hub_sensor_triggered = rdm_sensor_;
    unit.has_toolhead_sensor = true;
}

bool AmsBackendAce::driver_changes_tool_locked() const {
    if (toolchange_in_progress_) {
        return *toolchange_in_progress_;
    }
    // Without the flag, a target outside a running print that this screen sent
    // nothing for is taken for a failed toolchange's.
    return !api_ || own_op_ != AmsAction::IDLE ||
           print_blocks_filament_op(api_->printer_state().print_state().get_print_lifecycle(),
                                    /*backend_self_homes=*/false);
}

bool AmsBackendAce::apply_target_index_locked(std::optional<int> target_index,
                                              std::optional<bool> toolchange_in_progress) {
    // Caller holds mutex_. Absent means unchanged: notify frames carry only
    // changed fields.
    if (target_index) {
        target_index_ = *target_index;
    }
    if (toolchange_in_progress) {
        toolchange_in_progress_ = toolchange_in_progress;
    }

    const int prev_pending = system_info_.pending_target_slot;
    const AmsAction prev_action = system_info_.action;

    if (target_index_ >= 0 && target_index_ != system_info_.current_tool &&
        driver_changes_tool_locked()) {
        if (path_sensors_seen_ && !rdm_sensor_) {
            swap_hub_cleared_ = true;
        }
        const bool retracting =
            seat_loaded_ && path_sensors_seen_ && rdm_sensor_ && !swap_hub_cleared_;
        system_info_.pending_target_slot = slot_for_tool_locked(target_index_);
        const AmsAction action = system_info_.action;
        const bool moving = action == AmsAction::LOADING || action == AmsAction::UNLOADING;
        // An idle hub follows the target, and so does a motion the target already
        // drives. A load sent from this screen is driven too: its LOADING was set
        // before the driver said anything, and on a swap the seated tool must
        // retract first, so it reads UNLOADING while the hub sensor is made
        // (`retracting`) and LOADING after. Left standing, the target would
        // draw loaded through the sensors the outgoing strand still makes.
        if (action == AmsAction::IDLE ||
            ((driver_action_ || own_op_ != AmsAction::IDLE) && moving)) {
            system_info_.action = retracting ? AmsAction::UNLOADING : AmsAction::LOADING;
            driver_action_ = true;
        }
    } else {
        system_info_.pending_target_slot = -1;
        if (driver_action_ && (system_info_.action == AmsAction::LOADING ||
                               system_info_.action == AmsAction::UNLOADING)) {
            // A load or unload sent from here keeps its own action until its ack.
            system_info_.action = own_op_;
        }
        driver_action_ = false;
        swap_hub_cleared_ = false;
    }

    return system_info_.pending_target_slot != prev_pending || system_info_.action != prev_action;
}

bool AmsBackendAce::seat_from_local_index_locked(int slot_index) {
    // Caller holds mutex_.
    const int prev_slot = system_info_.current_slot;
    const int prev_tool = system_info_.current_tool;
    const bool prev_loaded = seat_loaded_;

    seat_loaded_ = (slot_index >= 0);
    system_info_.current_slot = slot_index;
    system_info_.current_tool = slot_index;

    return system_info_.current_slot != prev_slot || system_info_.current_tool != prev_tool ||
           seat_loaded_ != prev_loaded;
}

void AmsBackendAce::parse_ace_object(const json& data, int unit) {
    const helix::ace::ObjectDelta d = helix::ace::parse_ace_object(data);
    std::lock_guard<std::mutex> lock(mutex_);
    apply_ace_object_locked(d, unit);
}

void AmsBackendAce::apply_ace_object_locked(const helix::ace::ObjectDelta& d, int unit) {
    const bool from_instance = unit != kNotAnInstance;
    const int unit_index = std::max(unit, 0);

    // Drop the previous frame's derived seat before the slot loop rewrites
    // statuses, so check_hardware_event_clear and prev_slot_status_ compare
    // firmware against firmware. Re-derived at the bottom of this function.
    clear_seated_slot_stamp_locked();

    // Parse system info (model, protocol, firmware). The first unit's
    // firmware is the system's version; every unit keeps its own.
    if (d.model) {
        system_info_.type_name = "ACE";
    }
    {
        UnitState& state = unit_state_locked(unit_index);
        bool identity_changed = false;
        const auto take = [&identity_changed](std::string& field,
                                              const std::optional<std::string>& stated) {
            if (stated && field != *stated) {
                field = *stated;
                identity_changed = true;
            }
        };
        take(state.model, d.model);
        take(state.protocol, d.protocol);
        take(state.firmware, d.firmware);
        if (d.firmware && unit_index == 0) {
            system_info_.version = state.firmware;
        }
        if (from_instance && !state.reported) {
            state.reported = true;
            identity_changed = true;
        }
        if (identity_changed) {
            apply_unit_identities_locked();
        }
    }

    // Parse status string -> AmsAction. The shared vocabulary table is the one
    // AFC and Happy Hare read. Each unit states its own word, so this is the
    // only action write: one unit's "ready" does not end another's load.
    if (d.action) {
        set_unit_action_locked(unit_index, *d.action);
    }

    if (d.slots.refused_size > 0) {
        spdlog::warn("[ACE] Ignoring excessive slot count from get_status: {}",
                     d.slots.refused_size);
    }
    if (d.slots.entries) {
        apply_unit_slots_locked(d, unit_index);
    }

    // A frame that does not restate the link leaves it, and a state word the
    // reader does not know claims nothing. Only the ACEPRO driver states it:
    // another driver's object carrying `connection_state` leaves its unit connected.
    if (shows_each_instance_as_unit() && d.linked) {
        unit_state_locked(unit_index).link = *d.linked;
        if (static_cast<size_t>(unit_index) < system_info_.units.size()) {
            system_info_.units[static_cast<size_t>(unit_index)].connected = *d.linked;
        }
    }

    // Either outer-key spelling, either nested key set, plus the top-level
    // ambient `temp`. See helix::ace::read_dryer_state.
    DryerInfo& dryer = dryer_locked(unit_index);
    d.dryer.apply(dryer);

    // The unit's climate, updated in place: a frame without `humidity` keeps the
    // last reading.
    AmsUnit* env_unit = static_cast<size_t>(unit_index) < system_info_.units.size()
                            ? &system_info_.units[static_cast<size_t>(unit_index)]
                            : nullptr;
    if (env_unit != nullptr && dryer.current_temp_c > 0) {
        if (!env_unit->environment) {
            env_unit->environment.emplace();
        }
        env_unit->environment->temperature_c = dryer.current_temp_c;
    }
    if (env_unit != nullptr && d.humidity) {
        if (!env_unit->environment) {
            env_unit->environment.emplace();
        }
        env_unit->environment->humidity_pct = *d.humidity;
        env_unit->environment->has_humidity = true;
    }

    // ValgACE has no top-level "loaded_slot": the slot whose status reads
    // "loaded" is the seated one.
    if (env_unit != nullptr && d.first_loaded_entry &&
        *d.first_loaded_entry < env_unit->slots.size()) {
        seat_from_local_index_locked(env_unit->first_slot_global_index +
                                     static_cast<int>(*d.first_loaded_entry));
    }

    if (d.loaded_slot) {
        seat_from_local_index_locked(*d.loaded_slot);
    }

    // Native GoKlipper's current_filament. An empty or absent one means nothing
    // is loaded; current_slot then stays as load/unload left it rather than
    // being forced to -1.
    if (d.current_filament_slot) {
        seat_from_local_index_locked(*d.current_filament_slot);
    }

    // ACEPRO driver: the manager object states the seat ONLY as
    // `current_index`, the global tool index, and states it even when
    // nothing is loaded (-1) — so it must clear the seat too, or a TR/unload
    // would leave the previous slot reading loaded forever. Fourth and last
    // explicit signal; last one wins (#1069).
    if (d.current_index) {
        manager_states_seat_ = true;
        seat_from_tool_locked(*d.current_index);
    } else if (shows_each_instance_as_unit() && manager_states_seat_ && seat_loaded_ &&
               system_info_.current_tool >= 0) {
        // An instance frame: the manager can name a tool before the unit
        // carrying it reports its slots, so the seat is resolved again each
        // time a unit's slots or tool numbers may have arrived.
        seat_from_tool_locked(system_info_.current_tool);
    }

    apply_path_sensors_locked(d.sensors);

    // After the seat, the sensors and the status-derived action, so a
    // toolchange the driver started itself still reads as LOADING over a unit
    // status that stays "ready" through it, in the phase the hub sensor shows.
    apply_target_index_locked(d.target_index, d.toolchange_in_progress);

    // The master switch. Presence is the capability, so a rig without one is
    // left reporting no bypass rather than one that is permanently off.
    if (d.ace_pro_enabled) {
        ace_pro_enabled_seen_ = true;
        ace_pro_enabled_ = *d.ace_pro_enabled;
        system_info_.supports_bypass = !bypass_on_macro_.empty() && !bypass_off_macro_.empty();
    }

    if (d.feed_assist_slot) {
        unit_state_locked(unit_index).feed_assist_slot = *d.feed_assist_slot;
    }

    if (d.endless_spool_enabled) {
        endless_spool_seen_ = true;
        endless_spool_on_ = *d.endless_spool_enabled;
        system_info_.endless_spool_enabled = endless_spool_on_;
    }
    if (d.endless_spool_match_mode) {
        endless_spool_mode_ = *d.endless_spool_match_mode;
    }

    // All four seated signals (the ValgACE "loaded" scan, loaded_slot, native
    // current_filament, and the ACEPRO manager's current_index) have had
    // their say and arbitrated to one slot; publish that as the slot's own
    // status.
    apply_seated_slot_stamp_locked();
}

void AmsBackendAce::apply_unit_slots_locked(const helix::ace::ObjectDelta& d, int unit_index) {
    const auto& slots_arr = *d.slots.entries;

    const bool new_unit = static_cast<size_t>(unit_index) >= system_info_.units.size();
    AmsUnit& unit = unit_locked(unit_index);
    if (new_unit) {
        // Names the new unit and its neighbours.
        apply_unit_identities_locked();
    }
    if (shows_each_instance_as_unit()) {
        unit.hub_id = "ace"; // every unit feeds the one hub
    }
    if (unit.slots.size() != slots_arr.size()) {
        unit.slots.resize(slots_arr.size());
    }
    unit.connected = unit_state_locked(unit_index).link.value_or(true);
    if (index_units_locked()) {
        // The insert edge compares a bay with itself only, and a kept reading
        // is its own slot's, so a unit that moved re-baselines as after a
        // restart.
        prev_slot_status_.clear();
        pending_insert_reads_.clear();
        last_spool_evidence_.clear();
        unjudged_inserts_.clear();
        edited_over_tag_.clear();
        hub_readings_.clear();
    }

    bool tools_changed = false;
    for (size_t i = 0; i < slots_arr.size(); ++i) {
        if (slots_arr[i]) {
            tools_changed |= apply_slot_delta_locked(unit.slots[i], *slots_arr[i]);
        }
    }
    if (tools_changed) {
        publish_tool_map_locked();
    }
}

bool AmsBackendAce::apply_slot_delta_locked(SlotInfo& slot, const helix::ace::SlotDelta& entry) {
    const int idx = slot.global_index;
    if (shows_each_instance_as_unit()) {
        // Every ACEPRO slot feeds the printer's one extruder.
        slot.extruder_name = "extruder";
    }
    note_park_state_locked(idx, entry.park_state);
    // Published as the slot's tool so a Load with a tool seated is
    // planned as the toolchange the driver performs, and the step
    // bar shows its cut and retract. A frame naming none clears it.
    const bool tool_changed = slot.mapped_tool != entry.tool;
    slot.mapped_tool = entry.tool;

    // Parse status via the shared vocabulary map so the object path
    // and the REST fallback path can't drift.
    //
    // Each parsed value is also kept in a local for the lane
    // observations below, rather than read back off `slot`: the
    // override merge at the bottom of this loop rewrites that
    // member in place and leaves it rewritten for every later
    // frame, so an observation sourced from it would file a user's
    // own edit as the hub's memory.
    const bool frame_states_status = entry.status.has_value();
    std::optional<bool> observed_present;
    if (frame_states_status) {
        observed_present = slot_status_reports_filament(*entry.status);
        slot.status = *entry.status;
        note_driver_ready_locked(slot.global_index, *entry.status_word);
    }

    // A value that carries no colour leaves the bay showing the
    // last one the hub did state, rather than flipping it to
    // black - which is a colour ACE really does report.
    if (entry.identity_is_default) {
        show_no_filament_identity(slot);
    }
    const std::optional<uint32_t>& observed_color = entry.color;
    if (observed_color) {
        slot.color_rgb = *observed_color;
    }

    const std::optional<std::string>& observed_material = entry.material;
    if (observed_material) {
        slot.material = *observed_material;
    }

    // The rfid field is the bay's tag reader: only an identified
    // read states what is in the bay; without one the hub states its
    // own memory of it (prestonbrown/helixscreen#1710). A read in
    // progress leaves the evidence incomplete, so the insert edge
    // holds its verdict for a later frame.
    const helix::ace::TagRead tag_read = entry.tag_read;
    helix::ams::SpoolEvidence evidence;
    if (tag_read == helix::ace::TagRead::Identified) {
        evidence.material = observed_material.value_or(std::string{});
        evidence.color_rgb = observed_color;
        evidence.tag_read_complete = true;
    } else if (tag_read == helix::ace::TagRead::NoTag) {
        evidence.tag_read_complete = true;
    }

    // The hub reports an occupancy status and a colour. Neither is
    // an identity reading, so the colour is the hub's own memory of
    // what was last in the bay rather than proof of what is there.
    //
    // A frame that states no status for this bay files no sensed
    // record: one ingest replaces a source's record whole, so an
    // empty one would erase a live reading instead of repeating it.
    // A status ACE does not recognise DOES file one, with `present`
    // unset - the hub saying it does not know is news, and a record
    // whose field is unset is the only way to retract a reading.
    //
    // Filed ahead of the insert verdict: a repaint there would take a spool
    // that just arrived for absent.
    if (frame_states_status) {
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        sensed.present = observed_present;
        helix::ams::ingest(lane_id(idx), sensed);
    }

    // Insert-edge verdict. Must run BEFORE apply_resolved_lane so
    // the check sees firmware-truth (not the resolved view); once a
    // DifferentSpool clear has run, the lane declares nothing for
    // those fields and apply_resolved_lane leaves them as firmware
    // set them.
    //
    // First observation (no prev_slot_status_ entry) is a
    // BASELINE and must never fire a clear, matching IFS/Snapmaker
    // baseline semantics. Only call the helper when a prior status
    // was already recorded for this slot.
    const SlotStatus hub_status = slot.status;
    auto prev_it = prev_slot_status_.find(idx);
    if (prev_it != prev_slot_status_.end()) {
        check_hardware_event_clear(slot, idx, prev_it->second, hub_status, evidence);
    }
    prev_slot_status_[idx] = hub_status;
    // Remember the reading for the spool now in the bay, and keep
    // it across the empty interval: the reading of the spool that
    // left is the comparison side of the insert rule when the next
    // one arrives. Only a frame carrying a read writes it: a
    // no-read frame states hub memory, not what the reader got
    // off the occupant, and overwriting with it would lose the
    // comparison side while an insert is still pending. Must
    // follow the check, which reads the previous entry.
    if ((hub_status == SlotStatus::AVAILABLE || hub_status == SlotStatus::LOADED) &&
        evidence.tag_read_complete) {
        last_spool_evidence_[idx] = evidence;
    }

    // The cache record is filed on every pass, with only what this
    // frame stated in it. `slots` is one Klipper status field, so
    // Moonraker sends the array whole or not at all and a frame
    // that describes a bay describes all of it - there is no
    // partial identity for a whole-record write to narrow. It also
    // makes an absent sensed record provably a guard rather than a
    // translation that did not run.
    helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
    cache.color_rgb = observed_color;
    cache.material = observed_material;
    file_hub_reading_locked(idx, cache);
    apply_hub_temps_locked(idx, slot, entry);
    note_tag_frame_locked(idx, entry, observed_present);

    // Lay the lane over the hub's paint: the hub's own colour and
    // material where it holds them, the record for everything it
    // does not (and, on drivers that store no edit, for those too).
    apply_resolved_lane(slot, idx);
    return tool_changed;
}

const json* AmsBackendAce::select_ace_object(const json& status, std::string* matched_key,
                                             bool require_slots, const json* skip) {
    // One predicate for both selection passes (see the header doc): the
    // subscription-commit pass requires real slot data (a non-empty "slots"
    // array — the exact key parse_ace_object reads — so a manager-only object,
    // the ACEPRO driver's `ace` with ace_instances/current_index and no slots,
    // falls through to the REST bridge, #1069), while a notify delta needs
    // only a non-empty object the caller has not claimed for itself.
    auto matches = [&](const json& obj) {
        if (!obj.is_object() || obj.empty() || &obj == skip) {
            return false;
        }
        return !require_slots || object_carries_slots(obj);
    };

    // Preference order: filament_hub (native GoKlipper), then ace (community
    // ValgACE/BunnyACE), then ace_instance_N (ACEPRO driver —
    // #1107), so the choice is deterministic.
    if (const json* hub = json_util::find_member(status, "filament_hub"); hub && matches(*hub)) {
        if (matched_key)
            *matched_key = "filament_hub";
        return hub;
    }
    if (const json* ace = json_util::find_member(status, "ace"); ace && matches(*ace)) {
        if (matched_key)
            *matched_key = "ace";
        return ace;
    }
    if (const auto instance = lowest_ace_instance(status, matches)) {
        if (matched_key)
            *matched_key = ace_instance_key(instance->first);
        return instance->second;
    }
    return nullptr;
}

std::optional<std::pair<int, const json*>>
AmsBackendAce::lowest_ace_instance(const json& status,
                                   const std::function<bool(const json&)>& predicate) {
    for (const auto& instance : ace_instance_objects(status)) {
        if (predicate(*instance.second)) {
            return instance;
        }
    }
    return std::nullopt;
}

const json* AmsBackendAce::manager_ace_object(const json& status) {
    // Any slotless `ace` is the manager's half of the frame. A notify delta
    // carries only the fields that changed, so one stating just the endless
    // spool mode, a sensor or target_index names no current_index, and it
    // arrives beside whatever instance delta Klipper batched with it
    // (prestonbrown/helixscreen#1679).
    const json* ace_obj = json_util::find_object(status, "ace");
    if (!ace_obj) {
        return nullptr;
    }
    const json& ace = *ace_obj;
    if (ace.empty()) {
        return nullptr;
    }
    if (const json* slots = json_util::find_array(ace, "slots"); slots && !slots->empty()) {
        return nullptr; // slot-bearing ValgACE `ace` — the primary, not a manager
    }
    return &ace;
}

// REST Fallback (for BunnyACE/DuckACE)

void AmsBackendAce::start_rest_fallback() {
    use_rest_fallback_ = true;
    rest_stop_requested_.store(false);
    // Reap any prior thread before move-assignment. Reassigning to a joinable
    // std::thread calls std::terminate WITHOUT an active exception, regardless
    // of whether the loop has already exited (UBZQ94EE-class bug).
    if (rest_polling_thread_.joinable()) {
        rest_polling_thread_.join();
    }
    // EAGAIN under thread exhaustion throws std::system_error ([L083]).
    if (!helix::contain_exceptions("[ACE] Spawning the REST polling thread", [&] {
            rest_polling_thread_ = helix::make_thread(&AmsBackendAce::rest_polling_loop, this);
        })) {
        use_rest_fallback_ = false;
        return;
    }
    spdlog::info("[ACE] REST fallback polling started");
}

void AmsBackendAce::stop_rest_fallback() {
    if (!use_rest_fallback_)
        return;

    rest_stop_requested_.store(true);
    {
        std::lock_guard<std::mutex> lock(rest_stop_mutex_);
        rest_stop_cv_.notify_all();
    }
    if (rest_polling_thread_.joinable()) {
        rest_polling_thread_.join();
    }
    use_rest_fallback_ = false;
    spdlog::debug("[ACE] REST fallback polling stopped");
}

void AmsBackendAce::rest_polling_loop() {
    spdlog::debug("[ACE] REST polling thread started");

    poll_info();
    std::chrono::steady_clock::time_point last_data_poll{};
    auto full_rate_until = std::chrono::steady_clock::now() + kPollSettleWindow;

    while (!rest_stop_requested_.load()) {
        // /server/ace/info is OPTIONAL — best-effort retry until the cap for the
        // model/version it can supply, but its absence is NOT fatal: the
        // ACEPRO driver's bridge serves /status + /slots (which carry model +
        // slots) but NOT /info (#1069). Give up quietly after the cap.
        if (!info_fetched_.load() && info_fetch_failures_.load() < kMaxInfoFetchFailures) {
            poll_info();
        } else if (!info_fetched_.load() && info_fetch_failures_.load() == kMaxInfoFetchFailures) {
            spdlog::info("[ACE] /server/ace/info unavailable after {} attempts — "
                         "using /status + /slots (this driver has no /info endpoint).",
                         kMaxInfoFetchFailures);
            ++info_fetch_failures_;
        }

        // Data endpoints are the source of truth for slots (and model, via the
        // /status envelope) — poll them whatever info_fetched_ says. Gated on
        // it, the ACEPRO driver's backend would sit idle. While the plugin
        // pushes their answers the poll drops to a slow backstop.
        const auto now = std::chrono::steady_clock::now();
        if (rest_activity_.exchange(false) || rest_busy_.load()) {
            full_rate_until = now + kPollSettleWindow;
        }
        if (rest_data_poll_due(vendor_push_.pushing(), now - last_data_poll,
                               /*idle=*/now >= full_rate_until)) {
            last_data_poll = now;
            ++rest_data_polls_;
            poll_status();
            poll_slots();
        }

        std::unique_lock<std::mutex> lock(rest_stop_mutex_);
        rest_stop_cv_.wait_for(lock, std::chrono::milliseconds(kPollIntervalMs),
                               [this] { return rest_stop_requested_.load(); });
    }

    spdlog::debug("[ACE] REST polling thread exiting");
}

void AmsBackendAce::poll_info() {
    if (!api_) {
        return;
    }

    spdlog::debug("[ACE] Polling /server/ace/info");

    struct SyncState {
        std::mutex mtx;
        std::condition_variable cv;
        bool done{false};
    };
    auto state = std::make_shared<SyncState>();

    auto token = op_lifetime_.token();

    api_->rest().call_rest_get("/server/ace/info", [this, state, token](const RestResponse& resp) {
        // L081 Mechanism C: defer member access to main thread. The synchronous
        // waiter (state->cv) MUST be signaled regardless of owner liveness, so
        // we enqueue the parse defer first, then signal state->done + cv on the
        // bg thread before returning. The defer becomes a no-op if the owner
        // has been destroyed; the poll_info caller is unblocked either way.
        token.defer("AmsBackendAce::poll_info_apply", [this, resp]() {
            const json* result =
                resp.success ? json_util::find_member(resp.data, "result") : nullptr;
            if (result) {
                parse_info_response(*result);
                info_fetched_.store(true);
                info_fetch_failures_ = 0;
            } else {
                // /info is optional (#1069) — a failure here is NOT surfaced to
                // the user. The "bridge not found" error is gated on the DATA
                // endpoints (/status + /slots) failing instead; see poll_status.
                int failures = ++info_fetch_failures_;
                spdlog::debug("[ACE] /server/ace/info attempt {} failed (optional): {}", failures,
                              resp.error);
            }
        });

        {
            std::lock_guard<std::mutex> lock(state->mtx);
            state->done = true;
        }
        state->cv.notify_one();
    });

    std::unique_lock<std::mutex> lock(state->mtx);
    state->cv.wait_for(lock, std::chrono::seconds(5), [state] { return state->done; });
}

void AmsBackendAce::poll_status() {
    if (!api_) {
        return;
    }

    spdlog::trace("[ACE] Polling /server/ace/status");

    auto token = op_lifetime_.token();

    api_->rest().call_rest_get(kRestStatusPath, [this, token](const RestResponse& resp) {
        // L081 Mechanism C: defer member access (parse_status_response,
        // emit_event) to main thread.
        token.defer("AmsBackendAce::poll_status_apply", [this, resp]() {
            if (const json* result = rest_poll_result(resp)) {
                apply_rest_status(*result);
            } else {
                note_rest_status_failure(resp.error);
            }
        });
    });
}

void AmsBackendAce::note_rest_status_failure(const std::string& error) {
    int failures = ++data_fetch_failures_;
    spdlog::debug("[ACE] Status poll attempt {} failed: {}", failures, error);
    // Genuinely-missing-bridge case: the DATA endpoints are down and nothing
    // has ever succeeded. Surface it once. A working /slots resets
    // data_fetch_failures_, so this only fires when BOTH /status and /slots
    // are unavailable (#1069).
    if (failures == kMaxDataFetchFailures && !rest_data_ok_.load()) {
        spdlog::warn("[ACE] Moonraker ACE bridge not responding at /server/ace/status "
                     "after {} attempts — no ACE data endpoints available.",
                     failures);
        emit_event(kEventError, "ACE detected but Moonraker bridge not found. "
                                "Install the ace_status.py component for full ACE support.");
        helix::ui::queue_update("AmsBackendAce::poll_status", []() {
            publish_notice(
                {NoticeSeverity::WARNING,
                 lv_tr("ACE Moonraker bridge not found. Install ace_status.py for full support."),
                 6000});
        });
    }
}

void AmsBackendAce::poll_slots() {
    if (!api_) {
        return;
    }

    spdlog::trace("[ACE] Polling /server/ace/slots");

    auto token = op_lifetime_.token();

    api_->rest().call_rest_get(kRestSlotsPath, [this, token](const RestResponse& resp) {
        // L081 Mechanism C: defer member access (parse_slots_response,
        // emit_event) to main thread.
        token.defer("AmsBackendAce::poll_slots_apply", [this, resp]() {
            if (const json* result = rest_poll_result(resp)) {
                apply_rest_slots(*result);
            } else {
                spdlog::debug("[ACE] Slots poll failed: {}", resp.error);
            }
        });
    });
}

void AmsBackendAce::apply_rest_status(const json& result) {
    rest_data_ok_.store(true);
    data_fetch_failures_.store(0);
    if (parse_status_response(result)) {
        rest_activity_.store(true);
        emit_event(EVENT_STATE_CHANGED);
    }
    refresh_rest_busy();
}

void AmsBackendAce::apply_rest_slots(const json& result) {
    // A working /slots is sufficient data — latch data-ok and reset the
    // failure counter so the "bridge not found" error only fires when BOTH
    // data endpoints are down (#1069).
    rest_data_ok_.store(true);
    data_fetch_failures_.store(0);
    if (parse_slots_response(result)) {
        // REST fallback parses all slots at once — use STATE_CHANGED
        // (full-sync semantics) rather than SLOT_CHANGED without a slot_index.
        rest_activity_.store(true);
        emit_event(EVENT_STATE_CHANGED);
    }
    refresh_rest_busy();
}

void AmsBackendAce::refresh_rest_busy() {
    bool busy =
        api_ && job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        busy = busy || system_info_.action != AmsAction::IDLE || driver_action_ ||
               !pending_insert_reads_.empty() ||
               std::any_of(unit_states_.begin(), unit_states_.end(),
                           [](const auto& unit) { return unit.dryer.active; });
    }
    rest_busy_.store(busy);
}

void AmsBackendAce::refresh_vendor_push() {
    const helix::PluginFeatureProbe probe =
        helix::current_plugin_feature(kVendorPushFeature, kVendorPushMinVersion);
    const uint64_t connection = client_ ? client_->connection_generation() : 0;
    if (vendor_push_.update(probe.state, probe.seq, connection)) {
        spdlog::debug("[ACE] Bridge state pushed by the HelixPrint plugin; polling it once");
        poll_status();
        poll_slots();
    }
}

bool AmsBackendAce::rest_data_poll_due(bool pushing, std::chrono::steady_clock::duration since_last,
                                       bool idle) {
    if (pushing) {
        return since_last >= helix::kVendorPushBackstop;
    }
    return !idle || since_last >= kIdlePollInterval;
}

void AmsBackendAce::on_vendor_state(const json& payload) {
    if (!use_rest_fallback_ || !vendor_push_.pushing() || !payload.is_object()) {
        return;
    }
    // Each answer goes where the poll's answer would: data to its apply,
    // a status error to the same failure count and toast.
    auto status = payload.find("status");
    if (status != payload.end()) {
        if (rest_result_answered(*status)) {
            apply_rest_status(*status);
        } else {
            auto error = status->is_object() ? status->find("error") : status->end();
            note_rest_status_failure(error != status->end() ? error->dump() : "no answer");
        }
    }
    auto slots = payload.find("slots");
    if (slots != payload.end()) {
        if (rest_result_answered(*slots)) {
            apply_rest_slots(*slots);
        } else {
            spdlog::debug("[ACE] Pushed slots answer failed: {}", slots->dump());
        }
    }
}

// REST Response Parsing (fallback path)

void AmsBackendAce::parse_info_response(const json& data) {
    const helix::ace::InfoResponse info = helix::ace::parse_info_response(data);
    std::lock_guard<std::mutex> lock(mutex_);

    if (info.names_model) {
        system_info_.type_name = "ACE";
    }

    if (info.version) {
        system_info_.version = *info.version;
    }

    if (info.refused_slot_count) {
        spdlog::warn("[ACE] Ignoring invalid slot_count: {}", *info.refused_slot_count);
        return;
    }
    if (info.slot_count) {
        const int slot_count = *info.slot_count;

        AmsUnit& unit = unit_locked(0);
        if (unit.slots.size() != static_cast<size_t>(slot_count)) {
            const size_t known = unit.slots.size();
            unit.slots.resize(static_cast<size_t>(slot_count));
            for (size_t i = known; i < unit.slots.size(); ++i) {
                unit.slots[i].status = SlotStatus::UNKNOWN;
            }
        }
        (void)index_units_locked();
    }

    spdlog::info("[ACE] Detected: {} v{} with {} slots", system_info_.type_name,
                 system_info_.version, system_info_.total_slots);
}

bool AmsBackendAce::parse_status_response(const json& data) {
    const helix::ace::StatusResponse r = helix::ace::parse_status_response(data);
    std::lock_guard<std::mutex> lock(mutex_);
    bool changed = false;

    // The ACEPRO driver's /server/ace/status envelope carries model + firmware, so the
    // backend can identify the hardware without /server/ace/info (#1069).
    if (r.model) {
        system_info_.type_name = "ACE";
        if (!system_info_.units.empty()) {
            system_info_.units[0].name = *r.model;
        }
    }
    if (r.firmware) {
        system_info_.version = *r.firmware;
    }

    if (r.loaded_slot) {
        changed |= seat_from_local_index_locked(*r.loaded_slot);
    }

    if (r.names_manager) {
        raise_surface_locked(Surface::AceProBridge);
    }
    if (r.instance_index) {
        rest_instance_ = *r.instance_index;
    }

    // The ACEPRO driver's /status states the seat through the manager's
    // current_index instead of loaded_slot — same semantics, global tool
    // index with -1 meaning nothing loaded (#1069).
    if (r.manager_current_index) {
        manager_states_seat_ = true;
        apply_path_sensors_locked(r.manager_sensors);
        changed |= seat_from_tool_locked(*r.manager_current_index);
    }

    // A bridge `action` is authoritative; the ACEPRO driver's fallback reads
    // the UNIT's status, which can stay "ready" through a toolchange
    // (do_load_filament sets LOADING optimistically for exactly that case), so
    // an IDLE resolved from it must not demote an in-flight local load/unload.
    if (r.action) {
        const AmsAction action = *r.action;
        const bool demotes_in_flight_op = r.action_from_unit_status && action == AmsAction::IDLE &&
                                          (system_info_.action == AmsAction::LOADING ||
                                           system_info_.action == AmsAction::UNLOADING);
        if (!demotes_in_flight_op && action != system_info_.action) {
            system_info_.action = action;
            changed = true;
        }
    }

    // After the action parse, for the same reason as the object path.
    if (r.manager_object) {
        changed |=
            apply_target_index_locked(r.manager_target_index, r.manager_toolchange_in_progress);
    }

    r.dryer.apply(dryer_locked(0));

    // /status owns loaded_slot but never touches the slot vector; /slots owns
    // the slot vector but carries no seated field. Both ends re-derive the
    // stamp so whichever polled last leaves the two consistent.
    changed |= apply_seated_slot_stamp_locked();

    return changed;
}

bool AmsBackendAce::parse_slots_response(const json& data) {
    const helix::ace::SlotArray slots = helix::ace::read_slots(data);
    std::lock_guard<std::mutex> lock(mutex_);
    bool changed = false;

    if (slots.refused_size > 0) {
        spdlog::warn("[ACE] Ignoring excessive slot count: {}", slots.refused_size);
        return false;
    }
    if (!slots.entries) {
        return false;
    }

    const auto& slots_data = *slots.entries;

    AmsUnit& unit = unit_locked(0);
    if (unit.slots.size() != slots_data.size()) {
        unit.slots.resize(slots_data.size());
        changed = true;
    }
    // Every parse path numbers through the one indexer, so the unit's count and
    // the slots' own indices never go stale.
    (void)index_units_locked();

    // Un-stamp before the per-slot compare below, or a seated slot would read
    // as changed against firmware's "ready" on every 500 ms poll and emit a
    // STATE_CHANGED event forever.
    clear_seated_slot_stamp_locked();

    bool tools_changed = false;
    for (size_t i = 0; i < slots_data.size(); ++i) {
        if (!slots_data[i]) {
            continue;
        }
        const helix::ace::SlotDelta& entry = *slots_data[i];

        auto& slot = unit.slots[i];

        changed |= note_park_state_locked(static_cast<int>(i), entry.park_state);
        tools_changed |= slot.mapped_tool != entry.tool;
        slot.mapped_tool = entry.tool;

        const bool states_status = entry.status.has_value();
        std::optional<bool> observed_present;
        if (states_status) {
            const SlotStatus status = *entry.status;
            observed_present = slot_status_reports_filament(status);
            note_driver_ready_locked(slot.global_index, *entry.status_word);

            if (status != slot.status) {
                slot.status = status;
                changed = true;
            }
        }

        // What the slot showed before this poll, so a user declaration painted
        // back over the hub's values below is not a change every poll.
        const uint32_t shown_color = slot.color_rgb;
        const std::string shown_material = slot.material;

        if (entry.identity_is_default) {
            show_no_filament_identity(slot);
        }
        const std::optional<uint32_t>& observed_color = entry.color;
        if (observed_color) {
            slot.color_rgb = *observed_color;
        }

        const std::optional<std::string>& material = entry.material;
        if (material) {
            slot.material = *material;
        }

        // The bridge polls the same hub the subscription reads, so it files the
        // same account on the same lanes. Its values come from this response's
        // own keys rather than from `slot`, which a previous poll's diff has
        // already written - and which, on a rig that once ran the object path,
        // apply_resolved_lane has laid a user's declaration onto.
        const int idx = static_cast<int>(i);
        if (states_status) {
            helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
            sensed.present = observed_present;
            helix::ams::ingest(lane_id(idx), sensed);
        }

        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        cache.color_rgb = observed_color;
        cache.material = material;
        file_hub_reading_locked(idx, cache);

        apply_hub_temps_locked(idx, slot, entry);
        note_tag_frame_locked(idx, entry, observed_present);

        // A user's declaration outranks the hub's memory on this path too.
        apply_resolved_lane(slot, idx);
        if (slot.color_rgb != shown_color || slot.material != shown_material) {
            changed = true;
        }
    }

    if (tools_changed) {
        // The ACEPRO bridge names each slot's tool, as its instances do on
        // the object path; the seat and ACE_CHANGE_TOOL follow it.
        changed = true;
        publish_tool_map_locked();
        if (manager_states_seat_ && seat_loaded_ && system_info_.current_tool >= 0) {
            changed |= seat_from_tool_locked(system_info_.current_tool);
        }
    }

    // /slots carries no seated field, so re-apply what /status last resolved —
    // otherwise this poll would silently demote the loaded slot to AVAILABLE
    // and take can_unload_from_toolhead() with it.
    apply_seated_slot_stamp_locked();

    return changed;
}

// Device Actions

std::vector<helix::printer::DeviceSection> AmsBackendAce::get_device_sections() const {
    using helix::printer::device_section;
    std::vector<helix::printer::DeviceSection> sections = {
        device_section("filament_control", 0, TR_NOOP("Manual feed and retract operations")),
        device_section("maintenance", 1, TR_NOOP("Feed assist and bypass macros")),
    };
    std::lock_guard<std::mutex> lock(mutex_);
    if (endless_spool_seen_) {
        sections.push_back(
            device_section("endless_spool", 2, TR_NOOP("Switch to a backup slot on runout")));
    }
    return sections;
}

std::vector<helix::printer::DeviceAction> AmsBackendAce::get_device_actions() const {
    using DA = helix::printer::DeviceAction;
    std::vector<DA> actions = {
        DA::button("ace_manual_feed", "Manual Feed", "filament_control", "",
                   "Feed filament from current slot")
            .with_machine_motion(),
        DA::button("ace_manual_retract", "Manual Retract", "filament_control", "",
                   "Retract filament to current slot")
            .with_machine_motion(),
    };
    std::lock_guard<std::mutex> lock(mutex_);
    actions.push_back(feed_assist_action_locked());
    if (endless_spool_seen_) {
        actions.push_back(DA::dropdown("ace_endless_spool_mode", "Match Mode", "endless_spool",
                                       {"exact", "material", "next"}, endless_spool_mode_, "",
                                       "exact: same material and color. material: same material. "
                                       "next: any ready slot, even a different material"));
    }
    // Which macros throw the ACE master switch. The conventional pair is
    // ACE_BYPASS_ON/OFF; an owner whose macros are named differently picks them
    // here from the ones the printer reports.
    if (ace_pro_enabled_seen_ && !bypass_macro_options_.empty()) {
        auto& settings = helix::SettingsManager::instance();
        actions.push_back(DA::dropdown(
            "ace_bypass_on_macro", "Bypass on macro", "maintenance", bypass_macro_options_,
            helix::macro_choice_or_auto(settings.get_ace_bypass_on_macro()), "",
            "Which macro switches the ACE path off for bypass"));
        actions.push_back(DA::dropdown(
            "ace_bypass_off_macro", "Bypass off macro", "maintenance", bypass_macro_options_,
            helix::macro_choice_or_auto(settings.get_ace_bypass_off_macro()), "",
            "Which macro switches the ACE path back on"));
    }
    return actions;
}

helix::printer::DeviceAction AmsBackendAce::feed_assist_action_locked() const {
    // Caller holds mutex_.
    using DA = helix::printer::DeviceAction;
    std::any value;
    const int slot = system_info_.current_slot;
    if (const AmsUnit* unit = slot >= 0 ? system_info_.get_unit_for_slot(slot) : nullptr) {
        const auto index = static_cast<size_t>(unit->unit_index);
        if (index < unit_states_.size() && unit_states_[index].feed_assist_slot) {
            value = *unit_states_[index].feed_assist_slot == slot - unit->first_slot_global_index;
        }
    }
    DA action =
        DA::toggle("ace_feed_assist_toggle", "Feed Assist", "maintenance", std::move(value), "",
                   "The ACE pushes the loaded filament along with the extruder. The driver turns "
                   "Feed Assist on after a load");
    if (slot < 0) {
        action.enabled = false;
        // A seated tool whose unit has not reported its slots is loaded, just
        // not yet placed, which the execute path refuses the same way.
        action.disable_reason = names_unit_in_commands() && seat_loaded_
                                    ? TR_NOOP("The loaded slot is not known yet")
                                    : TR_NOOP("Load filament first");
    }
    return action;
}

std::string AmsBackendAce::slot_command(const std::string& verb, int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!names_unit_in_commands()) {
        return fmt::format("{} INDEX={}", verb, slot);
    }
    int instance = ace_instance_for_unit_locked(0);
    int local = slot;
    if (const AmsUnit* unit = system_info_.get_unit_for_slot(slot)) {
        instance = ace_instance_for_unit_locked(unit->unit_index);
        local = slot - unit->first_slot_global_index;
    }
    return fmt::format("{} INSTANCE={} INDEX={}", verb, instance, local);
}

std::string AmsBackendAce::ace_instance_key(int n) {
    return std::string(helix::ace::kInstanceObjectPrefix) + std::to_string(n);
}

AmsError AmsBackendAce::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    const bool slot_action = action_id == "ace_manual_feed" || action_id == "ace_manual_retract" ||
                             action_id == "ace_feed_assist_toggle";
    const int current_slot = get_current_slot();
    int slot = std::max(current_slot, 0);
    if (slot_action) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (current_slot < 0 && names_unit_in_commands() && seat_loaded_) {
            // A tool is seated whose unit has not reported its slots: the
            // first unit's slot 0 would feed a second strand into the path
            // that tool holds. With nothing seated the path is clear and the
            // first unit present is addressed, as slot 0 is on every driver.
            return AmsError(AmsResult::WRONG_STATE, "Seated tool has no known slot",
                            lv_tr("It has not reported its slots yet. Try again in a moment."), "");
        }
        if (current_slot < 0) {
            // Nothing seated: slot 0 of the first unit that is present.
            const auto first_present =
                std::find_if(system_info_.units.begin(), system_info_.units.end(),
                             [](const AmsUnit& u) { return !u.absent && u.slot_count > 0; });
            if (first_present != system_info_.units.end()) {
                slot = first_present->first_slot_global_index;
            }
        }
        const AmsUnit* unit = system_info_.get_unit_for_slot(slot);
        if (unit != nullptr && !unit_addressable_locked(unit->unit_index)) {
            // A gap in the chain: no instance answers to that INSTANCE=.
            return AmsError(AmsResult::WRONG_STATE, "No ACE instance for that slot",
                            lv_tr("It has not reported its slots yet. Try again in a moment."), "");
        }
    }

    if (action_id == "ace_manual_feed") {
        static constexpr int kManualFeedLength = 50;
        static constexpr int kManualFeedSpeed = 50;
        return execute_gcode(slot_command("ACE_FEED", slot) + fmt::format(" LENGTH={} SPEED={}",
                                                                          kManualFeedLength,
                                                                          kManualFeedSpeed));
    }

    if (action_id == "ace_manual_retract") {
        static constexpr int kManualRetractLength = 50;
        static constexpr int kManualRetractSpeed = 50;
        return execute_gcode(slot_command("ACE_RETRACT", slot) + fmt::format(" LENGTH={} SPEED={}",
                                                                             kManualRetractLength,
                                                                             kManualRetractSpeed));
    }

    if (action_id == "ace_feed_assist_toggle") {
        const auto [enable, err] = printer::device_action_value<bool>(value, "feed assist state");
        if (!err) {
            return err;
        }
        if (current_slot < 0) {
            spdlog::info("[ACE] Feed assist refused: no filament is loaded");
            return AmsError(AmsResult::WRONG_STATE, "No filament loaded for feed assist",
                            lv_tr("Load filament first"), "");
        }
        return execute_gcode(
            slot_command(enable ? "ACE_ENABLE_FEED_ASSIST" : "ACE_DISABLE_FEED_ASSIST", slot));
    }

    if (action_id == "ace_bypass_on_macro" || action_id == "ace_bypass_off_macro") {
        const auto [chosen, err] = printer::device_action_macro_choice(value);
        if (!err) {
            return err;
        }
        auto& settings = helix::SettingsManager::instance();
        if (action_id == "ace_bypass_on_macro") {
            settings.set_ace_bypass_on_macro(chosen);
        } else {
            settings.set_ace_bypass_off_macro(chosen);
        }
        helix::BypassMacros detected;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            detected = bypass_detected_;
        }
        set_bypass_macros(resolve_with_stored_bypass_choices(detected));
        emit_event(EVENT_STATE_CHANGED);
        return AmsErrorHelper::success();
    }

    if (action_id == "ace_endless_spool_mode") {
        const auto [mode, err] = printer::device_action_value<std::string>(value, "match mode");
        if (!err) {
            return err;
        }
        if (mode != "exact" && mode != "material" && mode != "next") {
            return AmsErrorHelper::invalid_parameter("Unknown endless spool match mode");
        }
        return execute_gcode("ACE_SET_ENDLESS_SPOOL_MODE MODE=" + mode);
    }

    return AmsErrorHelper::not_supported("Unknown ACE action: " + action_id);
}

// Endless Spool

helix::printer::EndlessSpoolCapabilities AmsBackendAce::get_endless_spool_capabilities() const {
    using namespace helix::printer;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!endless_spool_seen_) {
        return {};
    }
    EndlessSpoolEnabled enabled = EndlessSpoolEnabled::Off;
    if (endless_spool_on_) {
        enabled = endless_spool_config_locked().empty() ? EndlessSpoolEnabled::OnWithoutBackup
                                                        : EndlessSpoolEnabled::On;
    }
    return {.availability = EndlessSpoolAvailability::Available,
            .enabled = enabled,
            .editability = EndlessSpoolEditability::ReadOnly,
            .restriction = EndlessSpoolRestriction::FirmwareManaged,
            .switchable = true,
            .provider = {}};
}

AmsError AmsBackendAce::apply_endless_spool_enabled(bool enabled) {
    return send_endless_spool_switch(enabled ? "ACE_ENABLE_ENDLESS_SPOOL"
                                             : "ACE_DISABLE_ENDLESS_SPOOL");
}

helix::printer::EndlessSpoolConfig AmsBackendAce::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return endless_spool_config_locked();
}

void AmsBackendAce::note_driver_ready_locked(int global_index, const std::string& driver_status) {
    if (driver_status == "ready") {
        driver_ready_slots_.insert(global_index);
    } else {
        driver_ready_slots_.erase(global_index);
    }
}

helix::printer::EndlessSpoolConfig AmsBackendAce::endless_spool_config_locked() const {
    // Mirrors the driver's find_exact_match: only slots the driver calls
    // "ready" are swap targets, materials compare case- and edge-space-
    // insensitively, and an unknown material never matches in exact or
    // material mode, across every unit's slots.
    if (!endless_spool_seen_ || !endless_spool_on_ || system_info_.units.empty()) {
        return {};
    }
    const bool by_material = endless_spool_mode_ == "material";
    const bool by_next = endless_spool_mode_ == "next";
    auto normalized = [](std::string m) {
        auto not_space = [](unsigned char c) { return !std::isspace(c); };
        m.erase(m.begin(), std::find_if(m.begin(), m.end(), not_space));
        m.erase(std::find_if(m.rbegin(), m.rend(), not_space).base(), m.end());
        std::transform(m.begin(), m.end(), m.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return m;
    };
    std::map<std::tuple<std::string, uint32_t>, int> ids;
    std::vector<int> group_ids;
    for (const auto& unit : system_info_.units) {
        for (const auto& slot : unit.slots) {
            if (slot.global_index < 0 || !driver_ready_slots_.count(slot.global_index)) {
                continue;
            }
            const std::string material = normalized(slot.material);
            if (!by_next && (material.empty() || material == "unknown")) {
                continue;
            }
            if (group_ids.size() <= static_cast<size_t>(slot.global_index)) {
                group_ids.resize(static_cast<size_t>(slot.global_index) + 1, -1);
            }
            auto key = std::make_tuple(by_next ? std::string() : material,
                                       (by_next || by_material) ? 0u : slot.color_rgb);
            auto [it, inserted] = ids.try_emplace(key, static_cast<int>(ids.size()));
            group_ids[static_cast<size_t>(slot.global_index)] = it->second;
        }
    }
    return helix::printer::endless_spool_config_from_groups(group_ids);
}

// Slot Override Layering (shared FilamentSlotOverrideStore)

void AmsBackendAce::check_hardware_event_clear(SlotInfo& slot, int slot_index, SlotStatus prev,
                                               SlotStatus curr,
                                               const helix::ams::SpoolEvidence& inserted) {
    // "A spool was put in" is the status transition EMPTY -> present
    // (AVAILABLE / LOADED); what that insert does to the record is the insert
    // rule's verdict on the two tag readings. A LOADED -> EMPTY transition is
    // not an insert, and UNKNOWN is "no signal" on either side; callers must
    // only invoke this helper AFTER a valid prior observation has been
    // recorded (caller handles the baseline skip).
    const bool was_empty = (prev == SlotStatus::EMPTY);
    const bool is_present = (curr == SlotStatus::AVAILABLE || curr == SlotStatus::LOADED);
    if (!is_present) {
        // A bay that empties with an insert still waiting on its tag read
        // drops the insert: the spool left before the reader ever stated
        // one, and there is nothing in the bay to ask about.
        pending_insert_reads_.erase(slot_index);
        return;
    }
    if (!was_empty) {
        // Not an edge. The one thing a non-edge frame still owes is a
        // pending insert: the bay reported the spool on an earlier frame and
        // this one either carries the read it was waiting for, or is another
        // pass with none.
        auto pit = pending_insert_reads_.find(slot_index);
        if (pit == pending_insert_reads_.end())
            return;
        if (inserted.tag_read_complete) {
            judge_insert_locked(slot, slot_index, inserted);
            pending_insert_reads_.erase(pit);
        } else if (++pit->second >= kAcePendingReadParsePasses) {
            // The read never landed. An empty evidence is NoEvidence under
            // the rule, which offers the notice rather than clearing.
            judge_insert_locked(slot, slot_index, helix::ams::SpoolEvidence{});
            pending_insert_reads_.erase(pit);
        }
        return;
    }

    // EMPTY -> present, the insert edge. A frame carrying no read arms
    // rather than judges: the read can land frames later, and judging on
    // nothing would file every insert as no-evidence.
    if (!inserted.tag_read_complete) {
        spdlog::debug("[ACE] Slot {} inserted; tag read not landed yet, holding the verdict",
                      slot_index);
        pending_insert_reads_[slot_index] = 0;
        return;
    }
    judge_insert_locked(slot, slot_index, inserted);
}

void AmsBackendAce::judge_insert_locked(SlotInfo& slot, int slot_index,
                                        const helix::ams::SpoolEvidence& inserted) {
    std::optional<helix::ams::SpoolEvidence> before;
    if (const auto prev_reading = last_spool_evidence_.find(slot_index);
        prev_reading != last_spool_evidence_.end()) {
        before = prev_reading->second;
    }
    if (!lane_records_ready()) {
        // The reading before the first of them is the record's spool.
        unjudged_inserts_.try_emplace(slot_index, before, inserted).first->second.second = inserted;
        return;
    }
    judge_insert_locked(slot, slot_index, before, inserted);
}

bool AmsBackendAce::judge_insert_locked(SlotInfo& slot, int slot_index,
                                        const std::optional<helix::ams::SpoolEvidence>& before,
                                        const helix::ams::SpoolEvidence& inserted) {
    const auto verdict = helix::ams::classify_insert(before, inserted);

    if (verdict == helix::ams::InsertVerdict::NoEvidence) {
        // An insert the hardware read nothing about: the bay said no rfid, or
        // the previous occupant left no reading. Nothing contradicts the
        // record and nothing confirms it either, so ask rather than clear.
        spdlog::debug("[ACE] Slot {} inserted with no comparable tag reading; "
                      "offering the same-spool notice",
                      slot_index);
        lifetime_.token().defer("AmsBackendAce::judge_insert_locked",
                                [this, slot_index]() { ask_same_spool(slot_index, {}); });
        return false;
    }
    if (verdict != helix::ams::InsertVerdict::DifferentSpool) {
        spdlog::debug("[ACE] Slot {} inserted with the same tag reading; record stands",
                      slot_index);
        return false;
    }

    auto ovr_it = overrides_.find(slot_index);
    if (ovr_it == overrides_.end()) {
        spdlog::debug("[ACE] Slot {} inserted with a different tag reading; "
                      "no override to clear",
                      slot_index);
        return false;
    }

    spdlog::info("[ACE] Slot {} inserted with a different tag reading; clearing override",
                 slot_index);

    // Delegate erase + field reset + clear_async to the shared helper so
    // hardware-event clears and user-initiated clears share one field-reset
    // policy. Caller already holds mutex_.
    (void)ovr_it;
    clear_override_locked(slot_index, &slot);
    forget_user_temps_locked(slot_index);
    return true;
}

void AmsBackendAce::clear_slot_override(int slot_index) {
    if (defer_clear_to_firmware_write(slot_index)) {
        return;
    }
    // The lane half of Clear Spool: on ACEPRO the hub's own clear
    // (ACE_SET_SLOT EMPTY=1) went out with the cleared edit before this.
    AmsSubscriptionBackend::clear_slot_override(slot_index);
}

void AmsBackendAce::after_override_cleared_locked(int slot_index, SlotInfo& slot) {
    forget_user_temps_locked(slot_index);
    records_before_restart_.erase(slot_index);
    if (names_unit_in_commands()) {
        return;
    }
    refile_hub_reading_locked(slot_index);
    paint_slot_from_lane_locked(slot_index, slot);
}

void AmsBackendAce::repaint_slot_from_lane(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    SlotInfo* slot = mutable_slot_locked(slot_index);
    if (slot == nullptr) {
        return;
    }
    const std::string material = slot->material;
    const uint32_t color = slot->color_rgb;
    paint_slot_from_lane_locked(slot_index, *slot);
    if (names_unit_in_commands()) {
        slot->material = material;
        slot->color_rgb = color;
    }
}

void AmsBackendAce::paint_slot_from_lane_locked(int slot_index, SlotInfo& slot) {
    // The stamp comes off first, so the status it covers is painted, not LOADED.
    clear_seated_slot_stamp_locked();
    prepare_lane_repaint_locked(slot_index, slot);
    apply_resolved_lane(slot, slot_index);
    (void)apply_seated_slot_stamp_locked();
}

SlotInfo* AmsBackendAce::cached_slot_locked(int slot_index) {
    return names_unit_in_commands() ? nullptr : mutable_slot_locked(slot_index);
}

void AmsBackendAce::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    // An edit is staged before any source states all of it, so the staged
    // record is what a field no source states goes back to.
    const helix::ams::FilamentSlotOverride none;
    const auto it = overrides_.find(slot_index);
    const helix::ams::FilamentSlotOverride& held =
        it == overrides_.end() || it->second.external_mirror ? none : it->second;
    helix::ams::clear_lane_only_identity(slot, &held);
    set_spool_link(slot, spool_link_of(held));
    slot.color_name = held.color_name;
    slot.multi_color_hexes = held.multi_color_hexes;
    slot.color_mode = held.color_mode;
    slot.translucent = held.translucent.value_or(false);
    slot.remaining_weight_g = held.remaining_weight_g;
    slot.total_weight_g = held.total_weight_g;
    if (hub_readings_.count(slot_index) == 0) {
        return;
    }
    show_no_filament_identity(slot);
    if (!held.material.empty()) {
        slot.material = held.material;
    }
    if (held.color_set) {
        slot.color_rgb = held.color_rgb;
    }
}

void AmsBackendAce::on_lane_records_read_locked() {
    for (const auto& reading : hub_readings_) {
        refile_hub_reading_locked(reading.first);
    }
    lifetime_.token().defer("AmsBackendAce::compare_hub_materials", [this]() {
        judge_waiting_inserts();
        compare_hub_materials();
    });
}

void AmsBackendAce::describe_hub_material_locked(int slot_index, bool names_spool) {
    std::string& described = overrides_[slot_index].fingerprint;
    if (!names_spool && !described.empty()) {
        return;
    }
    const auto reading = hub_readings_.find(slot_index);
    const std::string material = reading == hub_readings_.end()
                                     ? std::string{}
                                     : reading->second.material.value_or(std::string{});
    described = filament::is_placeholder_type(material) ? std::string{} : material;
}

void AmsBackendAce::judge_waiting_inserts() {
    std::vector<int> cleared;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [slot_index, readings] : std::exchange(unjudged_inserts_, {})) {
            SlotInfo* slot = mutable_slot_locked(slot_index);
            if (slot == nullptr) {
                continue;
            }
            // The spool nothing was read about has left again: no question.
            if (slot_status_reports_filament(slot->status) != true &&
                helix::ams::classify_insert(readings.first, readings.second) ==
                    helix::ams::InsertVerdict::NoEvidence) {
                continue;
            }
            if (judge_insert_locked(*slot, slot_index, readings.first, readings.second)) {
                after_override_cleared_locked(slot_index, *slot);
                cleared.push_back(slot_index);
            }
        }
    }
    for (const int slot_index : cleared) {
        emit_event(kEventSlotChanged, std::to_string(slot_index));
    }
}

bool AmsBackendAce::tag_put_back_locked(int slot_index, const std::string& material) const {
    const auto idx = static_cast<size_t>(slot_index);
    const auto edited = edited_over_tag_.find(slot_index);
    return edited != edited_over_tag_.end() && edited->second == material &&
           idx < tag_readings_.size() && tag_readings_[idx].has_value();
}

void AmsBackendAce::compare_hub_materials() {
    std::vector<std::pair<int, std::string>> first;
    std::vector<std::pair<int, std::string>> changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [slot_index, reading] : hub_readings_) {
            const std::string material = reading.material.value_or(std::string{});
            const SlotInfo* slot = mutable_slot_locked(slot_index);
            if (!own_record_locked(slot_index) || filament::is_placeholder_type(material) ||
                slot == nullptr || slot_status_reports_filament(slot->status) != true) {
                continue;
            }
            const std::string& described = overrides_[slot_index].fingerprint;
            if (described.empty()) {
                first.emplace_back(slot_index, material);
            } else if (tag_put_back_locked(slot_index, material)) {
                if (described != material) {
                    first.emplace_back(slot_index, material);
                }
            } else if (names_another_material(described, material)) {
                changed.emplace_back(slot_index, material);
            }
        }
    }
    // An edit on its way to the hub is no news from it.
    const auto edit_out = [this](int slot_index) {
        return firmware_edit_out(slot_index) ||
               helix::ams::lane_sources(lane_id(slot_index)).pending.has_value();
    };
    for (const auto& [slot_index, material] : first) {
        if (!edit_out(slot_index) && hub_material_saved_[slot_index] != material) {
            hub_material_saved_[slot_index] = material;
            save_hub_material(slot_index, material);
        }
    }
    for (const auto& [slot_index, material] : changed) {
        if (!edit_out(slot_index)) {
            ask_same_spool(slot_index, material);
        }
    }
}

bool AmsBackendAce::own_record_locked(int slot_index) const {
    const auto held = overrides_.find(slot_index);
    const json* wire = lane_record_wire(slot_index);
    return override_store_ && held != overrides_.end() && !held->second.external_mirror &&
           wire != nullptr &&
           json_util::safe_string(*wire, "writer") == helix::ams::kLaneDataWriter &&
           !helix::ams::is_blank_own_record(*wire, held->second);
}

void AmsBackendAce::save_hub_material(int slot_index, const std::string& material) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!own_record_locked(slot_index) || overrides_[slot_index].fingerprint == material) {
            return;
        }
        overrides_[slot_index].fingerprint = material;
    }
    persist_override(slot_index, "Hub material");
}

void AmsBackendAce::ask_same_spool(int slot_index, const std::string& material) {
    // The notice stays away from the lane that feeds a print; a changed material
    // is asked about once the print is over.
    if (api_ && helix::ui::clear_spool_blocked_by_print(
                    api_->printer_state().print_state().get_print_lifecycle(),
                    slot_is_actively_loaded(slot_index))) {
        return;
    }
    spdlog::debug("[ACE] Slot {}: asking whether its record still describes the spool", slot_index);
    helix::publish_ui_request(
        {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, slot_index, nullptr, 0, material,
         [this, token = lifetime_.token(), slot_index, material]() {
             token.defer("AmsBackendAce::confirm_slot_record", [this, slot_index, material]() {
                 confirm_slot_record(slot_index, material);
             });
         }});
}

void AmsBackendAce::confirm_slot_record(int slot_index, const std::string& material) {
    {
        // A hub that states something else by now was not what the user saw.
        std::lock_guard<std::mutex> lock(mutex_);
        const auto reading = hub_readings_.find(slot_index);
        if (reading == hub_readings_.end() || reading->second.material != material) {
            return;
        }
    }
    save_hub_material(slot_index, material);
}

bool AmsBackendAce::lane_record_is_only_identity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !names_unit_in_commands();
}

std::optional<helix::ams::Observation>
AmsBackendAce::firmware_identity_locked(int slot_index) const {
    const auto it = hub_readings_.find(slot_index);
    if (it == hub_readings_.end()) {
        return std::nullopt;
    }
    // Behind a printer-side tool changer ACEPRO numbers its first slot past the
    // changer's own tools, and its lane sync numbers lanes the same way. A copy
    // under the slot's index would name another tool's lane.
    const SlotInfo* slot = slot_info_locked(slot_index);
    if (slot != nullptr && slot->mapped_tool >= 0 && slot->mapped_tool != slot_index) {
        return helix::ams::Observation(helix::ams::ObservationSource::Firmware);
    }
    return it->second;
}

void AmsBackendAce::file_hub_reading_locked(int slot_index, helix::ams::Observation& hub) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    hub_readings_.insert_or_assign(slot_index, hub);
    if (!names_unit_in_commands()) {
        helix::ace::yield_to_record(hub, helix::ams::lane_sources(lane).record);
    }
    helix::ams::ingest(lane, hub);
}

void AmsBackendAce::refile_hub_reading_locked(int slot_index) {
    const auto reading = hub_readings_.find(slot_index);
    if (reading == hub_readings_.end() || names_unit_in_commands()) {
        return;
    }
    helix::ams::Observation hub = reading->second;
    if (const auto held = overrides_.find(slot_index);
        held != overrides_.end() && !held->second.external_mirror) {
        helix::ace::yield_to_record(hub, helix::ams::record_observation(held->second));
    }
    helix::ams::ingest(lane_id(slot_index), hub);
}

} // namespace helix

#endif // HELIX_HAS_ACE
