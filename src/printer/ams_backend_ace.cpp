// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_ACE

#include "ams_backend_ace.h"

#include "ams_bypass_policy.h"
#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_tool_map_sync.h"
#include "core/run_after.h"
#include "core/text_io.h"
#include "core/update_queue.h"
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
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "rest_response.h"
#include "settings_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <string_view>
#include <tuple>

namespace helix {

using json = nlohmann::json;

namespace {

constexpr int kMaxInfoFetchFailures = 3;

/// Pinned to instance 0: asked for none, the ACEPRO bridge serves the instance whose number
/// equals current_index, a tool number, so the unit it serves would follow the seat. Other
/// bridges ignore the argument.
constexpr const char* kRestStatusPath = "/server/ace/status?instance=0";
constexpr const char* kRestSlotsPath = "/server/ace/slots?instance=0";

constexpr const char* kVendorStateHandler = "ace_vendor_state";

/// Parse passes an insert waits for its tag read before the user is asked instead.
constexpr int kPendingReadPasses = 8;

/// The ACEPRO bridge answers an instance it does not have with a result carrying only `error`:
/// a failed poll, not an empty unit.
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

/// Product names by the protocol a unit states. The first row is the default for an unknown or
/// unstated one; its raw word is never shown.
struct ProductName {
    std::string_view protocol;
    const char* name;
};
constexpr ProductName kProductNames[] = {
    {"ace1_json", "ACE Pro"},
    {"ace2_proto", "ACE Pro 2"},
};
constexpr const char* kDefaultProductName = kProductNames[0].name;

const char* ace_unit_short_name(const std::string& protocol) {
    for (const auto& row : kProductNames) {
        if (row.protocol == protocol) {
            return row.name;
        }
    }
    return kDefaultProductName;
}

// Finding the status objects

std::string ace_instance_key(int n) {
    return std::string(helix::ace::kInstanceObjectPrefix) + std::to_string(n);
}

bool has_instance_prefix(std::string_view key) {
    return key.substr(0, helix::ace::kInstanceObjectPrefix.size()) ==
           helix::ace::kInstanceObjectPrefix;
}

bool object_carries_slots(const json& obj) {
    const json* slots = json_util::find_array(obj, "slots");
    return slots && !slots->empty();
}

/// Every `ace_instance_N` member of @p status that is a non-empty object
/// numbered below kMaxUnits, sorted by N.
std::vector<std::pair<int, const json*>> ace_instance_objects(const json& status) {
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
            *number >= helix::ace::kMaxUnits) {
            spdlog::debug("[ACE] Ignoring '{}': not an ACE instance this backend shows", key);
            continue;
        }
        instances.emplace_back(*number, &it.value());
    }
    std::sort(instances.begin(), instances.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return instances;
}

/// The ACEPRO manager's half of a status frame: any `ace` without slots. A notify frame
/// carries only the fields that changed, so it need not name current_index.
const json* manager_ace_object(const json& status) {
    const json* ace = json_util::find_object(status, "ace");
    return ace && !ace->empty() && !object_carries_slots(*ace) ? ace : nullptr;
}

// Slots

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

AmsError no_instance_for_slot(int slot_index) {
    return AmsError(AmsResult::WRONG_STATE, "No ACE instance for that slot",
                    lv_tr("It has not reported its slots yet. Try again in a moment."), "",
                    slot_index);
}

} // namespace

nlohmann::json AmsBackendAce::required_status_objects(const helix::PrinterDiscovery& hw) {
    json objects = json::object();
    if (hw.mmu_type() != AmsType::ACE) {
        return objects;
    }
    if (hw.ace_object_names().empty()) {
        objects["ace"] = nullptr;
    }
    for (const auto& name : hw.ace_object_names()) {
        objects[name] = nullptr;
    }
    return objects;
}

AmsBackendAce::AmsBackendAce(IMoonrakerAPI* api, IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::ACE;
    system_info_.type_name = "ACE";
    system_info_.supports_bypass = false;
}

AmsBackendAce::~AmsBackendAce() {
    stop_rest_fallback();
}

// Lifecycle

void AmsBackendAce::on_started() {
    vendor_push_.reset();
    bool acepro = false;
    std::vector<std::string> instance_names;
    {
        // The first answer restates everything. Nothing carries over a disconnect: an old
        // status would read the first frame as an insert, and an old tag reading would compare
        // spools that never shared a bay.
        std::lock_guard<std::mutex> lock(mutex_);
        forget_bay_history_locked();
        parked_slots_.clear();
        hub_material_saved_.clear();
        surface_ = Surface::SingleObject;
        rest_instance_ = 0;
        for (auto& state : unit_states_) {
            // The dryer reading stays until a frame restates it.
            UnitState fresh;
            fresh.dryer = state.dryer;
            state = std::move(fresh);
        }
        instance_names = discovered_instances_;
        acepro = !instance_names.empty() && api_ && client_;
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

    if (!client_) {
        return;
    }

    helix::subscribe_vendor_state(*client_, kVendorStateHandler, kVendorPushVendor,
                                  lifetime_.token(),
                                  [this](const json& payload) { on_vendor_state(payload); });

    // Moonraker ignores names it lacks. A unit left out of the query has no slots until its
    // spools next change.
    json objects = {{"filament_hub", nullptr}, {"ace", nullptr}};
    if (instance_names.empty()) {
        for (int n = 0; n < kSlotsPerUnit; ++n) {
            instance_names.push_back(ace_instance_key(n));
        }
    }
    for (const auto& name : instance_names) {
        objects[name] = nullptr;
    }

    auto token = session_.token();
    client_->send_jsonrpc(
        "printer.objects.query", {{"objects", objects}},
        [this, token](const json& response) {
            token.defer("AmsBackendAce::initial_status", [this, response]() {
                const json* status = json_util::find_path(response, "result", "status");
                adopt_initial_status(status ? *status : json::object());
            });
        },
        [this, token](const MoonrakerError& err) {
            token.defer("AmsBackendAce::initial_status_failed", [this, err]() {
                spdlog::warn("[ACE] Initial status query failed: {}", err.message);
                adopt_initial_status(json::object());
            });
        });
}

void AmsBackendAce::adopt_initial_status(const json& status) {
    std::string matched_key;
    const json* source = select_ace_object(status, &matched_key);
    const auto instances = ace_instance_objects(status);
    const bool from_instances = source && has_instance_prefix(matched_key);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!instances.empty()) {
            raise_surface_locked(from_instances ? Surface::AceProObjects : Surface::AceProBridge);
        }
        if (!source && surface_ == Surface::AceProObjects) {
            surface_ = Surface::AceProBridge;
        }
    }
    if (!source) {
        // A driver without get_status(), or an ACEPRO manager alone (#1069).
        spdlog::info("[ACE] No status object carries slots; reading the REST bridge");
        keep_units(1);
        start_rest_fallback();
        return;
    }
    spdlog::info("[ACE] Reading slots from Klipper '{}'", matched_key);
    const json* manager = manager_ace_object(status);
    if (from_instances) {
        keep_units(static_cast<size_t>(parse_instances_then_manager(instances, nullptr, manager)));
    } else {
        parse_instances_then_manager({}, source, manager);
        keep_units(1);
    }
    info_fetched_.store(true);
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAce::on_stopping() {
    // Joins the REST thread, which never takes the mutex_ held here.
    stop_rest_fallback();
    session_.invalidate();
    ++lane_sync_ask_;
    vendor_push_.reset();
    if (client_) {
        helix::unsubscribe_vendor_state(*client_, kVendorStateHandler);
    }
}

void AmsBackendAce::handle_status(const json& status) {
    if (use_rest_fallback_) {
        // The bridge is the source; a status frame is only the tick that
        // notices the plugin starting or stopping its push, and a print.
        refresh_vendor_push();
        refresh_rest_busy();
        return;
    }

    const json* manager = manager_ace_object(status);
    const auto instances = ace_instance_objects(status);
    if (instances.empty()) {
        const json* source = select_ace_object(status, nullptr, /*require_slots=*/true);
        if (!source) {
            source = select_ace_object(status, nullptr, /*require_slots=*/false, manager);
        }
        if (!source && !manager) {
            return;
        }
        parse_instances_then_manager({}, source, manager);
    } else {
        // Only an instance with slots moves the backend onto the object path: a slotless delta
        // on a rig the REST bridge serves must not write the unit the bridge owns.
        const bool carries_slots =
            std::any_of(instances.begin(), instances.end(),
                        [](const auto& unit) { return object_carries_slots(*unit.second); });
        bool parse_units = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            raise_surface_locked(carries_slots ? Surface::AceProObjects : Surface::AceProBridge);
            parse_units = shows_each_instance_as_unit();
        }
        parse_instances_then_manager(parse_units ? instances : decltype(instances){}, nullptr,
                                     manager);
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
    if (manager) {
        parse_ace_object(*manager);
    }
    return unit_count;
}

void AmsBackendAce::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_index_ = -1;
        toolchange_in_progress_.reset();
        driver_action_ = false;
        swap_hub_cleared_ = false;
        forget_unit_motion_locked();
    }
    AmsEngineBackend::on_klipper_restarted();
}

// Where the lane records live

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

// Path

bool AmsBackendAce::seat_at_nozzle_locked() const {
    // A seated tool outranks the sensors: both are still made with filament in the nozzle. Not
    // while the driver swaps it out, nor while a feed it retries keeps target_index on the
    // seated tool short of the toolhead sensor. The sensor ends that, because the driver
    // persists target_index and can leave it set on a tool that is loaded.
    return system_info_.filament_loaded && !driver_action_ &&
           !(path_sensors_seen_ && target_index_ >= 0 && !toolhead_sensor_);
}

bool AmsBackendAce::path_empty_under_seat_locked() const {
    return seat_loaded_ && !driver_action_ && path_sensors_seen_ && !rdm_sensor_ &&
           !toolhead_sensor_;
}

PathSegment AmsBackendAce::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seat_at_nozzle_locked()) {
        return PathSegment::NOZZLE;
    }
    // Nothing at the nozzle, so anything the sensors see is a strand in flight.
    if (toolhead_sensor_) {
        return PathSegment::TOOLHEAD;
    }
    return rdm_sensor_ ? PathSegment::OUTPUT : PathSegment::NONE;
}

PathSegment AmsBackendAce::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.current_slot == slot_index && seat_at_nozzle_locked()) {
        return PathSegment::NOZZLE;
    }
    const SlotInfo* slot = system_info_.get_slot_global(slot_index);
    if (!slot || (slot->status != SlotStatus::AVAILABLE && slot->status != SlotStatus::LOADED)) {
        return PathSegment::NONE;
    }
    // A parked strand draws where the hub sensor would place it.
    return slot_parked_at_hub_locked(slot_index) ? PathSegment::OUTPUT : PathSegment::SPOOL;
}

bool AmsBackendAce::slot_parked_at_hub_locked(int slot_index) const {
    // Anything the driver is doing, and the seated slot, are placed by the action, the seat and
    // the sensors, never by a remembered park.
    return !driver_action_ && target_index_ < 0 && system_info_.action == AmsAction::IDLE &&
           system_info_.current_slot != slot_index && parked_slots_.count(slot_index) != 0;
}

PathSegment AmsBackendAce::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.action == AmsAction::ERROR ? PathSegment::HUB : PathSegment::NONE;
}

// Jobs

AmsError AmsBackendAce::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    const auto no_bypass = [] {
        return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                        lv_tr("This system does not support bypass mode"), "");
    };
    switch (want.kind) {
    case JobKind::Load:
    case JobKind::Select:
        plan.target_slot = want.target;
        break;
    case JobKind::ChangeTool:
        plan.target_slot = slot_for_tool_locked(want.target);
        break;
    case JobKind::Unload:
        plan.gcode = "ACE_CHANGE_TOOL TOOL=-1";
        plan.action = AmsAction::UNLOADING;
        plan.firmware_phases = true;
        plan.nozzle_done = true;
        return AmsErrorHelper::success();
    case JobKind::Recover:
    case JobKind::Reset:
        if (native_hub_) {
            return not_offered(want);
        }
        plan.gcode = want.kind == JobKind::Recover ? "ACE_RECOVER" : "ACE_RESET";
        plan.needs_idle = want.kind == JobKind::Reset;
        return AmsErrorHelper::success();
    case JobKind::BypassOn:
    case JobKind::BypassOff: {
        const bool on = want.kind == JobKind::BypassOn;
        plan.gcode = on ? bypass_macros_.on : bypass_macros_.off;
        plan.needs_idle = true;
        // The owner can force the controls on without there being a macro to send.
        if (plan.gcode.empty() || !helix::bypass_available_for(system_info_)) {
            return no_bypass();
        }
        if (on && seat_loaded_) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is still loaded. Unload it before enabling bypass."),
                            "");
        }
        return AmsErrorHelper::success();
    }
    case JobKind::Cancel:
        // A change holds Klipper's queue to its end. A TOOL=-1 sent meanwhile would run after
        // it and unload what it loaded.
        return not_offered(want);
    }

    if (AmsError valid = validate_slot_index_locked(plan.target_slot); !valid.success()) {
        return valid;
    }
    const int tool = tool_for_slot_locked(plan.target_slot);
    if (tool < 0) {
        return AmsErrorHelper::invalid_parameter(
            fmt::format("ACE slot {} has no tool from the driver yet", plan.target_slot));
    }
    // With another tool seated the driver retracts it first.
    const bool swaps = seat_loaded_ && system_info_.current_slot >= 0 &&
                       system_info_.current_slot != plan.target_slot;
    plan.gcode = "ACE_CHANGE_TOOL TOOL=" + std::to_string(tool);
    plan.action = swaps ? AmsAction::UNLOADING : AmsAction::LOADING;
    plan.firmware_phases = true;
    plan.nozzle_done = true;
    return AmsErrorHelper::success();
}

void AmsBackendAce::on_job_ended_locked(JobKind /*kind*/, const JobPlan& plan, JobOutcome outcome) {
    if (plan.action == AmsAction::IDLE) {
        return; // moved no filament
    }
    forget_unit_motion_locked();
    if (outcome == JobOutcome::Ran && !manager_states_seat_) {
        seat_from_local_index_locked(plan.target_slot);
        apply_seated_slot_stamp_locked();
    }
}

void AmsBackendAce::forget_unit_motion_locked() {
    for (auto& unit : unit_states_) {
        if (ams_action_is_busy(unit.action)) {
            unit.action = AmsAction::IDLE;
        }
    }
}

bool AmsBackendAce::driver_changes_tool_locked() const {
    if (toolchange_in_progress_) {
        return *toolchange_in_progress_;
    }
    // Without the flag, a target outside a running print that this screen sent
    // nothing for is taken for a failed toolchange's.
    return !api_ || job_.running() ||
           print_blocks_filament_op(api_->printer_state().print_state().get_print_lifecycle(),
                                    /*backend_self_homes=*/false);
}

bool AmsBackendAce::report_firmware_action_locked() {
    // Each unit has its own word, so one reading "ready" does not end another's load.
    const auto acting =
        std::find_if(unit_states_.begin(), unit_states_.end(),
                     [](const UnitState& u) { return u.action != AmsAction::IDLE; });
    AmsAction action = acting == unit_states_.end() ? AmsAction::IDLE : acting->action;
    int target_slot = -1;
    driver_action_ = false;
    if (target_index_ >= 0 && target_index_ != system_info_.current_tool &&
        driver_changes_tool_locked()) {
        if (path_sensors_seen_ && !rdm_sensor_) {
            swap_hub_cleared_ = true;
        }
        target_slot = slot_for_tool_locked(target_index_);
        // The units read "ready" through a toolchange, so the driver's target says there is
        // one. A seated tool retracts first: UNLOADING keeps the path on its lane until the
        // strand clears the hub.
        if (action == AmsAction::IDLE || action == AmsAction::LOADING ||
            action == AmsAction::UNLOADING) {
            const bool retracting =
                seat_loaded_ && path_sensors_seen_ && rdm_sensor_ && !swap_hub_cleared_;
            action = retracting ? AmsAction::UNLOADING : AmsAction::LOADING;
            driver_action_ = true;
        }
    } else {
        swap_hub_cleared_ = false;
    }
    const auto shown = std::make_pair(system_info_.action, system_info_.pending_target_slot);
    report_action_locked(action, target_slot);
    return shown != std::make_pair(system_info_.action, system_info_.pending_target_slot);
}

// Edits

helix::ams::EditPlan AmsBackendAce::plan_edit_locked(int slot_index, const SlotInfo& /*before*/,
                                                     const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    if (!names_unit_in_commands()) {
        return plan; // nothing writes a slot, so the lane record is the edit
    }
    const AmsUnit* unit = system_info_.get_unit_for_slot(slot_index);
    if (unit == nullptr || !unit_addressable_locked(unit->unit_index)) {
        plan.refusal = no_instance_for_slot(slot_index);
        return plan;
    }
    plan.refusal = ace_material_refusal(edited.material, slot_index);
    if (plan.refusal) {
        return plan;
    }
    plan.command = set_slot_gcode_locked(slot_index, edited);
    if (plan.command.empty()) {
        plan.refusal =
            AmsError(AmsResult::WRONG_STATE,
                     fmt::format("ACE_SET_SLOT needs a material and a nozzle "
                                 "temperature (material '{}')",
                                 edited.material),
                     lv_tr("the ACE needs a material and its nozzle temperature"), "", slot_index);
    }
    return plan;
}

std::function<void()> AmsBackendAce::on_edit_started_locked(int slot_index, const SlotInfo& before,
                                                            const SlotInfo& edited) {
    std::function<void()> put_back;
    if (names_unit_in_commands()) {
        const auto tag = tag_readings_.find(slot_index);
        const bool over_tag =
            tag != tag_readings_.end() &&
            edited_over_tag_.try_emplace(slot_index, tag->second.material.value_or("")).second;
        std::optional<std::string> held;
        if (const auto hub = hub_readings_.find(slot_index); hub != hub_readings_.end()) {
            held = std::exchange(hub->second.material, edited.material);
        }
        put_back = [this, slot_index, over_tag, held, sent = edited.material] {
            std::lock_guard<std::mutex> lock(mutex_);
            if (over_tag) {
                edited_over_tag_.erase(slot_index);
            }
            const auto hub = hub_readings_.find(slot_index);
            if (hub != hub_readings_.end() && hub->second.material == sent) {
                hub->second.material = held;
            }
        };
    }
    describe_hub_material_locked(slot_index, before.material != edited.material ||
                                                 !(spool_link_of(before) == spool_link_of(edited)));
    return put_back;
}

std::string AmsBackendAce::set_slot_gcode_locked(int slot_index, const SlotInfo& info) const {
    // ACE_SET_SLOT takes the whole inventory entry: COLOR=R,G,B, MATERIAL= and
    // TEMP=1..300 are all required, or EMPTY=1 for a slot with none.
    if (info.material.empty() && !helix::ams::is_declarable_color(info.color_rgb)) {
        return slot_command_locked("ACE_SET_SLOT", slot_index) + " EMPTY=1";
    }
    helix::ams::FilamentSlotOverride temps;
    temps.material = info.material;
    helix::ams::populate_temps_from_slot_info(temps, info);
    const int nozzle = helix::ams::resolved_temps(temps).nozzle_temp;
    if (info.material.empty() || nozzle <= 0 || nozzle > 300) {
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
    return slot_command_locked("ACE_SET_SLOT", slot_index) +
           fmt::format(" COLOR={},{},{} MATERIAL={} TEMP={}", (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF,
                       rgb & 0xFF, IMoonrakerAPI::quoted_gcode_param_value(info.material), nozzle);
}

std::string AmsBackendAce::slot_command_locked(const char* verb, int slot) const {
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

AmsError AmsBackendAce::can_set_tool_mapping(int /*tool_number*/, int /*slot_index*/) const {
    return AmsErrorHelper::not_supported("Tool mapping");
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

// Discovery and bypass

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
    bypass_macros_ = std::move(macros);
    system_info_.supports_bypass =
        ace_pro_enabled_seen_ && !bypass_macros_.on.empty() && !bypass_macros_.off.empty();
}

bool AmsBackendAce::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ace_pro_enabled_seen_ && !ace_pro_enabled_;
}

// Dryer

const DryerInfo* AmsBackendAce::dryer_locked(int unit) const {
    static const DryerInfo kUnreported = helix::ace::ace_pro_dryer_info();
    const auto u = static_cast<size_t>(unit);
    return unit >= 0 && u < unit_states_.size() ? &unit_states_[u].dryer : &kUnreported;
}

AmsError AmsBackendAce::dryer_instance_locked(int unit, std::string& argument) const {
    if (names_unit_in_commands()) {
        if (!unit_addressable_locked(unit)) {
            return AmsErrorHelper::invalid_parameter(fmt::format("no ACE unit {}", unit));
        }
        argument = " INSTANCE=" + std::to_string(ace_instance_for_unit_locked(unit));
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendAce::dryer_start_gcode_locked(const DryingRequest& request,
                                                 std::string& gcode) const {
    // The engine starts a dryer at any time; the ACE refuses one while it moves filament.
    if (AmsError busy = check_preconditions(); !busy.success()) {
        return busy;
    }
    std::string instance;
    if (AmsError refused = dryer_instance_locked(request.unit, instance); !refused.success()) {
        return refused;
    }
    gcode = fmt::format("ACE_START_DRYING{} TEMP={} DURATION={}", instance,
                        static_cast<int>(request.temp_c), request.duration_min);
    return AmsErrorHelper::success();
}

AmsError AmsBackendAce::dryer_stop_gcode_locked(int unit, std::string& gcode) const {
    std::string instance;
    if (AmsError refused = dryer_instance_locked(unit, instance); !refused.success()) {
        return refused;
    }
    gcode = "ACE_STOP_DRYING" + instance;
    return AmsErrorHelper::success();
}

// Units and tools

AmsBackendAce::UnitState& AmsBackendAce::unit_state_locked(int unit) {
    const auto index = static_cast<size_t>(std::max(unit, 0));
    if (unit_states_.size() <= index) {
        unit_states_.resize(index + 1);
    }
    return unit_states_[index];
}

bool AmsBackendAce::unit_addressable_locked(int unit) const {
    return unit >= 0 && static_cast<size_t>(unit) < system_info_.units.size() &&
           !system_info_.units[static_cast<size_t>(unit)].absent;
}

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

AmsUnit& AmsBackendAce::unit_locked(int unit) {
    const auto wanted = static_cast<size_t>(std::max(unit, 0));
    while (system_info_.units.size() <= wanted) {
        AmsUnit created;
        created.unit_index = static_cast<int>(system_info_.units.size());
        created.name = kDefaultProductName;
        created.connected = created.unit_index == static_cast<int>(wanted);
        if (!created.connected) {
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

int AmsBackendAce::slot_for_tool_locked(int tool) const {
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
    if (const SlotInfo* slot = system_info_.get_slot_global(slot_index);
        slot && slot->mapped_tool >= 0) {
        return slot->mapped_tool;
    }
    return shows_each_instance_as_unit() ? -1 : slot_index;
}

// The seat

bool AmsBackendAce::seat_from_local_index_locked(int slot_index) {
    const int prev_slot = system_info_.current_slot;
    const int prev_tool = system_info_.current_tool;
    const bool prev_loaded = seat_loaded_;

    seat_loaded_ = (slot_index >= 0);
    system_info_.current_slot = slot_index;
    system_info_.current_tool = slot_index;

    return system_info_.current_slot != prev_slot || system_info_.current_tool != prev_tool ||
           seat_loaded_ != prev_loaded;
}

bool AmsBackendAce::seat_from_tool_locked(int tool) {
    if (tool < 0) {
        return seat_from_local_index_locked(-1);
    }
    const int prev_slot = system_info_.current_slot;
    const int prev_tool = system_info_.current_tool;
    const bool prev_loaded = seat_loaded_;

    seat_loaded_ = true;
    system_info_.current_tool = tool;
    system_info_.current_slot = slot_for_tool_locked(tool);

    return system_info_.current_slot != prev_slot || system_info_.current_tool != prev_tool ||
           seat_loaded_ != prev_loaded;
}

void AmsBackendAce::clear_seated_slot_stamp_locked() {
    if (seated_stamp_slot_ < 0) {
        return;
    }
    SlotInfo* slot = system_info_.get_slot_global(seated_stamp_slot_);
    // A rebuilt slot holds the firmware's own status already.
    if (slot != nullptr && slot->status == SlotStatus::LOADED) {
        slot->status = seated_stamp_prev_;
    }
    seated_stamp_slot_ = -1;
    seated_stamp_prev_ = SlotStatus::UNKNOWN;
}

bool AmsBackendAce::apply_seated_slot_stamp_locked() {
    clear_seated_slot_stamp_locked();
    const bool was_loaded = system_info_.filament_loaded;
    system_info_.filament_loaded = seat_loaded_ && !path_empty_under_seat_locked();
    if (system_info_.filament_loaded) {
        if (SlotInfo* slot = system_info_.get_slot_global(system_info_.current_slot)) {
            seated_stamp_slot_ = system_info_.current_slot;
            seated_stamp_prev_ = slot->status;
            slot->status = SlotStatus::LOADED;
        }
    }
    return system_info_.filament_loaded != was_loaded;
}

void AmsBackendAce::apply_path_sensors_locked(const helix::ace::PathSensors& sensors) {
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

// Reading a frame

void AmsBackendAce::parse_ace_object(const json& data, int unit) {
    const helix::ace::ObjectDelta d = helix::ace::parse_ace_object(data);
    std::lock_guard<std::mutex> lock(mutex_);
    apply_ace_object_locked(d, unit);
}

void AmsBackendAce::apply_unit_identity_locked(const helix::ace::ObjectDelta& d, int unit) {
    UnitState& state = unit_state_locked(unit);
    bool changed = false;
    const auto take = [&changed](std::string& field, const std::optional<std::string>& stated) {
        if (stated && field != *stated) {
            field = *stated;
            changed = true;
        }
    };
    take(state.model, d.model);
    take(state.protocol, d.protocol);
    take(state.firmware, d.firmware);
    if (d.firmware && unit <= 0) {
        system_info_.version = state.firmware;
    }
    if (unit != kNotAnInstance && !state.reported) {
        state.reported = true;
        changed = true;
    }
    if (changed) {
        apply_unit_identities_locked();
    }
}

void AmsBackendAce::apply_unit_climate_locked(const helix::ace::ObjectDelta& d, int unit_index) {
    DryerInfo& dryer = unit_state_locked(unit_index).dryer;
    d.dryer.apply(dryer);
    watch_dryer_locked(unit_index, dryer);
    if (static_cast<size_t>(unit_index) >= system_info_.units.size()) {
        return;
    }
    auto& environment = system_info_.units[static_cast<size_t>(unit_index)].environment;
    if (!environment && (dryer.current_temp_c > 0 || d.humidity)) {
        environment.emplace();
    }
    if (dryer.current_temp_c > 0) {
        environment->temperature_c = dryer.current_temp_c;
    }
    if (d.humidity) {
        environment->humidity_pct = *d.humidity;
        environment->has_humidity = true;
    }
}

void AmsBackendAce::apply_ace_object_locked(const helix::ace::ObjectDelta& d, int unit) {
    const int unit_index = std::max(unit, 0);
    clear_seated_slot_stamp_locked();

    apply_unit_identity_locked(d, unit);
    if (d.action) {
        unit_state_locked(unit_index).action = *d.action;
    }
    if (d.feed_assist_slot) {
        unit_state_locked(unit_index).feed_assist_slot = *d.feed_assist_slot;
    }
    if (d.slots.refused_size > 0) {
        spdlog::warn("[ACE] Ignoring excessive slot count: {}", d.slots.refused_size);
    }
    if (d.slots.entries) {
        apply_unit_slots_locked(*d.slots.entries, unit_index, /*judge_inserts=*/true);
    }
    // Only the ACEPRO driver states the link: another driver's `connection_state` leaves its
    // unit connected.
    if (shows_each_instance_as_unit() && d.linked) {
        unit_state_locked(unit_index).link = *d.linked;
        if (static_cast<size_t>(unit_index) < system_info_.units.size()) {
            system_info_.units[static_cast<size_t>(unit_index)].connected = *d.linked;
        }
    }
    apply_unit_climate_locked(d, unit_index);

    // Each driver states the seat its own way; the last one stated wins. ValgACE marks the slot
    // itself. GoKlipper leaves current_filament empty with nothing loaded, and the seat then
    // stays as the last load or unload left it.
    if (d.first_loaded_entry && static_cast<size_t>(unit_index) < system_info_.units.size()) {
        const AmsUnit& from = system_info_.units[static_cast<size_t>(unit_index)];
        if (*d.first_loaded_entry < from.slots.size()) {
            seat_from_local_index_locked(from.first_slot_global_index +
                                         static_cast<int>(*d.first_loaded_entry));
        }
    }
    if (d.loaded_slot) {
        seat_from_local_index_locked(*d.loaded_slot);
    }
    if (d.current_filament_slot) {
        seat_from_local_index_locked(*d.current_filament_slot);
    }
    if (d.current_index) {
        manager_states_seat_ = true;
        seat_from_tool_locked(*d.current_index);
    }

    apply_path_sensors_locked(d.sensors);
    if (d.target_index) {
        target_index_ = *d.target_index;
    }
    if (d.toolchange_in_progress) {
        toolchange_in_progress_ = d.toolchange_in_progress;
    }
    report_firmware_action_locked();

    if (d.ace_pro_enabled) {
        ace_pro_enabled_seen_ = true;
        ace_pro_enabled_ = *d.ace_pro_enabled;
        system_info_.supports_bypass = !bypass_macros_.on.empty() && !bypass_macros_.off.empty();
    }
    if (d.endless_spool_enabled) {
        endless_spool_seen_ = true;
        endless_spool_on_ = *d.endless_spool_enabled;
        system_info_.endless_spool_enabled = endless_spool_on_;
    }
    if (d.endless_spool_match_mode) {
        endless_spool_mode_ = *d.endless_spool_match_mode;
    }

    apply_seated_slot_stamp_locked();
}

bool AmsBackendAce::apply_unit_slots_locked(
    const std::vector<std::optional<helix::ace::SlotDelta>>& entries, int unit_index,
    bool judge_inserts) {
    const bool new_unit = static_cast<size_t>(unit_index) >= system_info_.units.size();
    AmsUnit& unit = unit_locked(unit_index);
    if (new_unit) {
        apply_unit_identities_locked(); // names its neighbors too
    }
    if (shows_each_instance_as_unit()) {
        unit.hub_id = "ace"; // every unit feeds the one hub
    }
    bool changed = unit.slots.size() != entries.size();
    unit.slots.resize(entries.size());
    unit.connected = unit_state_locked(unit_index).link.value_or(true);
    if (index_units_locked()) {
        forget_bay_history_locked(); // it is kept by slot number
    }

    bool tools_changed = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i]) {
            const int tool = unit.slots[i].mapped_tool;
            changed |= apply_slot_delta_locked(unit.slots[i], *entries[i], judge_inserts);
            tools_changed |= unit.slots[i].mapped_tool != tool;
        }
    }
    if (tools_changed) {
        publish_tool_map_locked();
    }
    // The manager can name a tool before the unit carrying it reports its slots.
    if (manager_states_seat_ && seat_loaded_ && system_info_.current_tool >= 0) {
        changed |= seat_from_tool_locked(system_info_.current_tool);
    }
    return changed;
}

bool AmsBackendAce::apply_slot_delta_locked(SlotInfo& slot, const helix::ace::SlotDelta& entry,
                                            bool judge_inserts) {
    const int idx = slot.global_index;
    const auto shown = [&] {
        return std::make_tuple(slot.status, slot.color_rgb, slot.material, slot.mapped_tool,
                               parked_slots_.count(idx));
    };
    const auto before = shown();

    if (shows_each_instance_as_unit()) {
        slot.extruder_name = "extruder"; // the printer's one
    }
    if (entry.park_state == helix::ace::ParkState::Parked) {
        parked_slots_.insert(idx);
    } else {
        parked_slots_.erase(idx);
    }
    slot.mapped_tool = entry.tool;

    std::optional<bool> present;
    if (entry.status) {
        slot.status = *entry.status;
        present = slot_status_reports_filament(*entry.status);
        if (*entry.status_word == "ready") {
            driver_ready_slots_.insert(idx);
        } else {
            driver_ready_slots_.erase(idx);
        }
        // An unknown status is filed too: it is what retracts a reading. Filed ahead of the
        // insert check, whose repaint would take a spool that just arrived for absent.
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        sensed.present = present;
        helix::ams::ingest(lane_id(idx), sensed);
    }

    // A value that carries no color leaves the last one the hub stated.
    if (entry.identity_is_default) {
        show_no_filament_identity(slot);
    }
    if (entry.color) {
        slot.color_rgb = *entry.color;
    }
    if (entry.material) {
        slot.material = *entry.material;
    }

    if (judge_inserts) {
        // Only an identified read states what is in the bay. Without one the hub states its
        // own memory of it (#1710).
        helix::ams::SpoolEvidence read;
        if (entry.tag_read == helix::ace::TagRead::Identified) {
            read.material = entry.material.value_or(std::string{});
            read.color_rgb = entry.color;
        }
        read.tag_read_complete = entry.tag_read == helix::ace::TagRead::Identified ||
                                 entry.tag_read == helix::ace::TagRead::NoTag;
        // Ahead of the lane's overlay, so a record it clears is not painted.
        check_insert_locked(slot, read);
    }

    // From the entry, never from `slot`: earlier overlays may have left a user's edit there.
    helix::ams::Observation hub(helix::ams::ObservationSource::Firmware);
    hub.color_rgb = entry.color;
    hub.material = entry.material;
    file_hub_reading_locked(idx, std::move(hub));
    note_tag_frame_locked(idx, entry, present);

    // ACEPRO keeps one temperature per slot, `temp`.
    const int temp = entry.temp.value_or(0);
    auto& [temp_min, temp_max] = hub_temps_[idx];
    temp_min = entry.temp_min.value_or(temp > 0 ? temp : temp_min);
    temp_max = entry.temp_max.value_or(temp > 0 ? temp : temp_max);
    show_hub_temps_locked(idx, slot);

    overlay_lane_locked(idx, slot);
    return shown() != before;
}

const json* AmsBackendAce::select_ace_object(const json& status, std::string* matched_key,
                                             bool require_slots, const json* skip) {
    const auto matches = [&](const json* obj) {
        return obj && obj->is_object() && !obj->empty() && obj != skip &&
               (!require_slots || object_carries_slots(*obj));
    };
    const auto pick = [&](std::string key, const json* obj) {
        if (matched_key) {
            *matched_key = std::move(key);
        }
        return obj;
    };
    for (const char* key : {"filament_hub", "ace"}) {
        if (const json* obj = json_util::find_member(status, key); matches(obj)) {
            return pick(key, obj);
        }
    }
    for (const auto& [n, obj] : ace_instance_objects(status)) {
        if (matches(obj)) {
            return pick(ace_instance_key(n), obj);
        }
    }
    return nullptr;
}

// What is in a bay

void AmsBackendAce::forget_bay_history_locked() {
    forget_bays_locked();
    pending_insert_reads_.clear();
    last_spool_evidence_.clear();
    unjudged_inserts_.clear();
    edited_over_tag_.clear();
    hub_readings_.clear();
    hub_temps_.clear();
}

void AmsBackendAce::note_tag_frame_locked(int slot_index, const helix::ace::SlotDelta& entry,
                                          std::optional<bool> present) {
    using helix::ace::TagRead;
    if (present == false) {
        edited_over_tag_.erase(slot_index);
    }
    // An emptied bay holds no spool to have a tag, and a finished read that found none, or a
    // frame stating the hub's memory, ends the last one. A read not finished yet leaves it.
    if (present == false || entry.tag_read == TagRead::NoTag || entry.tag_read == TagRead::Memory) {
        tag_readings_.erase(slot_index);
        return;
    }
    if (entry.tag_read != TagRead::Identified) {
        return;
    }
    helix::ams::TagReading reading;
    reading.material = entry.material;
    if (entry.color && helix::ams::is_declarable_color(*entry.color)) {
        reading.color_rgb = entry.color;
    }
    if (entry.temp_min.value_or(0) > 0) {
        reading.nozzle_temp_min = *entry.temp_min;
    }
    if (entry.temp_max.value_or(0) > 0) {
        reading.nozzle_temp_max = *entry.temp_max;
    }
    if (reading.empty()) {
        tag_readings_.erase(slot_index);
        return;
    }
    // The edit can precede the read that states the tag's material.
    if (const auto edited = edited_over_tag_.find(slot_index);
        edited != edited_over_tag_.end() && edited->second.empty()) {
        edited->second = reading.material.value_or("");
    }
    tag_readings_.insert_or_assign(slot_index, std::move(reading));
}

std::optional<helix::ams::TagReading> AmsBackendAce::tag_reading(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto reading = tag_readings_.find(slot_index);
    return reading == tag_readings_.end() ? std::nullopt : std::optional(reading->second);
}

void AmsBackendAce::check_insert_locked(SlotInfo& slot, const helix::ams::SpoolEvidence& read) {
    const int idx = slot.global_index;
    const auto present = slot_status_reports_filament(slot.status);
    const bool put_in = spool_put_in_locked(idx, present);
    if (present == false) {
        pending_insert_reads_.erase(idx); // the spool left before it was read
    }
    if (present != true) {
        return;
    }
    // The read can land frames after the spool does.
    if (put_in) {
        pending_insert_reads_[idx] = 0;
    }
    if (const auto waiting = pending_insert_reads_.find(idx);
        waiting != pending_insert_reads_.end()) {
        if (!put_in) {
            ++waiting->second;
        }
        if (read.tag_read_complete || waiting->second >= kPendingReadPasses) {
            pending_insert_reads_.erase(waiting);
            judge_insert_locked(slot, read);
        }
    }
    if (read.tag_read_complete) {
        last_spool_evidence_[idx] = read;
    }
}

void AmsBackendAce::judge_insert_locked(SlotInfo& slot, const helix::ams::SpoolEvidence& inserted) {
    const int idx = slot.global_index;
    std::optional<helix::ams::SpoolEvidence> before;
    if (const auto last = last_spool_evidence_.find(idx); last != last_spool_evidence_.end()) {
        before = last->second;
    }
    if (!lane_records_ready()) {
        // The reading before the first of them is the record's spool.
        unjudged_inserts_.try_emplace(idx, before, inserted).first->second.second = inserted;
        return;
    }
    (void)judge_insert_locked(slot, before, inserted);
}

bool AmsBackendAce::judge_insert_locked(SlotInfo& slot,
                                        const std::optional<helix::ams::SpoolEvidence>& before,
                                        const helix::ams::SpoolEvidence& inserted) {
    const int idx = slot.global_index;
    switch (helix::ams::classify_insert(before, inserted)) {
    case helix::ams::InsertVerdict::NoEvidence:
        // Nothing contradicts the record and nothing confirms it.
        spdlog::debug("[ACE] Slot {} inserted with no comparable tag reading", idx);
        offer_same_spool(idx);
        return false;
    case helix::ams::InsertVerdict::SameSpool:
        return false;
    case helix::ams::InsertVerdict::DifferentSpool:
        break;
    }
    if (overrides_.count(idx) == 0) {
        return false;
    }
    spdlog::info("[ACE] Slot {} inserted with a different tag reading; clearing override", idx);
    clear_override_locked(idx, &slot);
    return true;
}

void AmsBackendAce::judge_waiting_inserts() {
    std::vector<int> cleared;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [slot_index, readings] : std::exchange(unjudged_inserts_, {})) {
            SlotInfo* slot = system_info_.get_slot_global(slot_index);
            if (slot == nullptr) {
                continue;
            }
            // The spool nothing was read about has left again: no question.
            if (slot_status_reports_filament(slot->status) != true &&
                helix::ams::classify_insert(readings.first, readings.second) ==
                    helix::ams::InsertVerdict::NoEvidence) {
                continue;
            }
            if (judge_insert_locked(*slot, readings.first, readings.second)) {
                after_override_cleared_locked(slot_index, *slot);
                cleared.push_back(slot_index);
            }
        }
    }
    for (const int slot_index : cleared) {
        emit_event(kEventSlotChanged, std::to_string(slot_index));
    }
}

// The hub's reading against the lane record

void AmsBackendAce::after_override_cleared_locked(int slot_index, SlotInfo& slot) {
    records_before_restart_.erase(slot_index);
    if (!names_unit_in_commands()) {
        refile_hub_reading_locked(slot_index);
        repaint_locked(slot_index, slot);
    }
}

void AmsBackendAce::repaint_slot_from_lane(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (SlotInfo* slot = system_info_.get_slot_global(slot_index)) {
        repaint_locked(slot_index, *slot);
    }
}

void AmsBackendAce::show_hub_temps_locked(int slot_index, SlotInfo& slot) const {
    const auto stated = hub_temps_.find(slot_index);
    std::tie(slot.nozzle_temp_min, slot.nozzle_temp_max) =
        stated == hub_temps_.end() ? std::pair(0, 0) : stated->second;
    slot.bed_temp = 0; // no driver states one
}

void AmsBackendAce::repaint_locked(int slot_index, SlotInfo& slot) {
    const SlotInfo shown = slot;
    // The stamp comes off first, so the status it covers is painted, not LOADED.
    clear_seated_slot_stamp_locked();
    paint_lane_locked(slot_index, slot);
    (void)apply_seated_slot_stamp_locked();
    if (names_unit_in_commands()) {
        slot.material = shown.material;
        slot.color_rgb = shown.color_rgb;
        slot.nozzle_temp_min = shown.nozzle_temp_min;
        slot.nozzle_temp_max = shown.nozzle_temp_max;
    }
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
    show_hub_temps_locked(slot_index, slot);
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
    lifetime_.token().defer("AmsBackendAce::lane_records_read", [this]() {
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

bool AmsBackendAce::tag_put_back_locked(int slot_index, const std::string& material) const {
    const auto edited = edited_over_tag_.find(slot_index);
    return edited != edited_over_tag_.end() && edited->second == material &&
           tag_readings_.count(slot_index) != 0;
}

void AmsBackendAce::compare_hub_materials() {
    std::vector<std::pair<int, std::string>> adopted;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [slot_index, reading] : hub_readings_) {
            const std::string material = reading.material.value_or(std::string{});
            const SlotInfo* slot = system_info_.get_slot_global(slot_index);
            // An edit on its way to the hub is no news from it.
            if (!own_record_locked(slot_index) || filament::is_placeholder_type(material) ||
                slot == nullptr || slot_status_reports_filament(slot->status) != true ||
                edit_answer_out_locked(slot_index) ||
                helix::ams::lane_sources(lane_id(slot_index)).pending) {
                continue;
            }
            const std::string& described = overrides_[slot_index].fingerprint;
            if (described.empty() || tag_put_back_locked(slot_index, material)) {
                if (described != material &&
                    std::exchange(hub_material_saved_[slot_index], material) != material) {
                    adopted.emplace_back(slot_index, material);
                }
            } else if (names_another_material(described, material)) {
                offer_same_spool(slot_index, material, [this, slot = slot_index, material] {
                    {
                        // A hub that states something else by now was not what the user saw.
                        std::lock_guard<std::mutex> guard(mutex_);
                        const auto now = hub_readings_.find(slot);
                        if (now == hub_readings_.end() || now->second.material != material) {
                            return;
                        }
                    }
                    save_hub_material(slot, material);
                });
            }
        }
    }
    for (const auto& [slot_index, material] : adopted) {
        save_hub_material(slot_index, material);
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
    const SlotInfo* slot = system_info_.get_slot_global(slot_index);
    if (slot != nullptr && slot->mapped_tool >= 0 && slot->mapped_tool != slot_index) {
        return helix::ams::Observation(helix::ams::ObservationSource::Firmware);
    }
    return it->second;
}

void AmsBackendAce::file_hub_reading_locked(int slot_index, helix::ams::Observation hub) {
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

// REST bridge

void AmsBackendAce::start_rest_fallback() {
    use_rest_fallback_ = true;
    rest_stop_requested_.store(false);
    // Assigning over a joinable std::thread terminates, even once its loop has exited.
    if (rest_polling_thread_.joinable()) {
        rest_polling_thread_.join();
    }
    // Out of threads, the constructor throws.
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
    poll_info();
    std::chrono::steady_clock::time_point last_data_poll{};
    auto full_rate_until = std::chrono::steady_clock::now() + kPollSettleWindow;

    while (!rest_stop_requested_.load()) {
        // The ACEPRO bridge has no /info, and /status and /slots carry all it would say, so
        // they are polled whether or not it ever answers (#1069).
        if (!info_fetched_.load() && info_fetch_failures_.load() < kMaxInfoFetchFailures) {
            poll_info();
        }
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

    struct SyncState {
        std::mutex mtx;
        std::condition_variable cv;
        bool done{false};
    };
    auto state = std::make_shared<SyncState>();
    auto token = session_.token();

    api_->rest().call_rest_get("/server/ace/info", [this, state, token](const RestResponse& resp) {
        token.defer("AmsBackendAce::poll_info_apply", [this, resp]() {
            const json* result =
                resp.success ? json_util::find_member(resp.data, "result") : nullptr;
            if (result) {
                parse_info_response(*result);
                info_fetched_.store(true);
                info_fetch_failures_ = 0;
            } else {
                spdlog::debug("[ACE] /server/ace/info attempt {} failed (optional): {}",
                              ++info_fetch_failures_, resp.error);
            }
        });
        // Signaled whether or not the backend is still there: the REST thread waits on it.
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
    auto token = session_.token();
    api_->rest().call_rest_get(kRestStatusPath, [this, token](const RestResponse& resp) {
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
    const int failures = ++data_fetch_failures_;
    spdlog::debug("[ACE] Status poll attempt {} failed: {}", failures, error);
    // A working /slots resets the count, so this is a printer without a bridge (#1069).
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
    auto token = session_.token();
    api_->rest().call_rest_get(kRestSlotsPath, [this, token](const RestResponse& resp) {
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
    rest_data_ok_.store(true);
    data_fetch_failures_.store(0);
    if (parse_slots_response(result)) {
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

void AmsBackendAce::parse_info_response(const json& data) {
    const helix::ace::InfoResponse info = helix::ace::parse_info_response(data);
    std::lock_guard<std::mutex> lock(mutex_);
    if (info.version) {
        system_info_.version = *info.version;
    }
    if (info.refused_slot_count) {
        spdlog::warn("[ACE] Ignoring invalid slot_count: {}", *info.refused_slot_count);
        return;
    }
    if (info.slot_count) {
        SlotInfo unread;
        unread.status = SlotStatus::UNKNOWN;
        unit_locked(0).slots.resize(static_cast<size_t>(*info.slot_count), unread);
        (void)index_units_locked();
    }
    spdlog::info("[ACE] Bridge v{} with {} slots", system_info_.version, system_info_.total_slots);
}

bool AmsBackendAce::parse_status_response(const json& data) {
    const helix::ace::StatusResponse r = helix::ace::parse_status_response(data);
    std::lock_guard<std::mutex> lock(mutex_);
    bool changed = false;

    if (r.model && !system_info_.units.empty()) {
        system_info_.units[0].name = *r.model;
    }
    if (r.firmware) {
        system_info_.version = *r.firmware;
    }
    if (r.names_manager) {
        raise_surface_locked(Surface::AceProBridge);
    }
    if (r.instance_index) {
        rest_instance_ = *r.instance_index;
    }

    if (r.loaded_slot) {
        changed |= seat_from_local_index_locked(*r.loaded_slot);
    }
    if (r.manager_current_index) {
        manager_states_seat_ = true;
        apply_path_sensors_locked(r.manager_sensors);
        changed |= seat_from_tool_locked(*r.manager_current_index);
    }

    if (r.action) {
        unit_state_locked(0).action = *r.action;
    }
    if (r.manager_target_index) {
        target_index_ = *r.manager_target_index;
    }
    if (r.manager_toolchange_in_progress) {
        toolchange_in_progress_ = r.manager_toolchange_in_progress;
    }
    changed |= report_firmware_action_locked();

    DryerInfo& dryer = unit_state_locked(0).dryer;
    r.dryer.apply(dryer);
    watch_dryer_locked(0, dryer);

    changed |= apply_seated_slot_stamp_locked();
    return changed;
}

bool AmsBackendAce::parse_slots_response(const json& data) {
    const helix::ace::SlotArray slots = helix::ace::read_slots(data);
    if (slots.refused_size > 0) {
        spdlog::warn("[ACE] Ignoring excessive slot count: {}", slots.refused_size);
    }
    if (!slots.entries) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    clear_seated_slot_stamp_locked();
    // No insert is judged from the bridge's polls.
    const bool changed = apply_unit_slots_locked(*slots.entries, 0, /*judge_inserts=*/false);
    apply_seated_slot_stamp_locked();
    return changed;
}

// Device actions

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
    using DA = helix::printer::DeviceAction;
    std::any value; // none until the unit has said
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

AmsError AmsBackendAce::device_action_slot_locked(int& slot) const {
    slot = system_info_.current_slot;
    if (slot < 0) {
        if (names_unit_in_commands() && seat_loaded_) {
            // Feeding any other slot would push a second strand into the path the seated tool
            // holds.
            return AmsError(AmsResult::WRONG_STATE, "Seated tool has no known slot",
                            lv_tr("It has not reported its slots yet. Try again in a moment."), "");
        }
        // Nothing seated: slot 0 of the first unit that is present.
        const auto first =
            std::find_if(system_info_.units.begin(), system_info_.units.end(),
                         [](const AmsUnit& u) { return !u.absent && u.slot_count > 0; });
        slot = first == system_info_.units.end() ? 0 : first->first_slot_global_index;
    }
    const AmsUnit* unit = system_info_.get_unit_for_slot(slot);
    return unit != nullptr && !unit_addressable_locked(unit->unit_index)
               ? no_instance_for_slot(-1)
               : AmsErrorHelper::success();
}

AmsError AmsBackendAce::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    const bool feed = action_id == "ace_manual_feed";
    if (feed || action_id == "ace_manual_retract") {
        std::string gcode;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            int slot = -1;
            if (AmsError refused = device_action_slot_locked(slot); !refused.success()) {
                return refused;
            }
            gcode = slot_command_locked(feed ? "ACE_FEED" : "ACE_RETRACT", slot);
        }
        return execute_gcode(gcode + " LENGTH=50 SPEED=50");
    }

    if (action_id == "ace_feed_assist_toggle") {
        const auto [enable, err] = printer::device_action_value<bool>(value, "feed assist state");
        if (!err) {
            return err;
        }
        std::string gcode;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            int slot = -1;
            if (AmsError refused = device_action_slot_locked(slot); !refused.success()) {
                return refused;
            }
            if (system_info_.current_slot < 0) {
                return AmsError(AmsResult::WRONG_STATE, "No filament loaded for feed assist",
                                lv_tr("Load filament first"), "");
            }
            gcode = slot_command_locked(
                enable ? "ACE_ENABLE_FEED_ASSIST" : "ACE_DISABLE_FEED_ASSIST", slot);
        }
        return execute_gcode(gcode);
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

// Endless spool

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

} // namespace helix

#endif // HELIX_HAS_ACE
