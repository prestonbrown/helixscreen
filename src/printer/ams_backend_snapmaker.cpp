// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker.h"

#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_error.h"
#include "ams_fault_event.h"
#include "ams_lane_nouns.h"
#include "ams_state.h"
#include "app_globals.h"
#include "batch_feed_reconcile.h"
#include "color_utils.h"
#include "config.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "firmware_fault_codes.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "macro_patterns.h"
#include "moonraker_api.h"
#include "multiace_status.h"
#include "notice.h"
#include "pause_cause.h"
#include "post_op_cooldown_manager.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "snapmaker_channel_state.h"
#include "snapmaker_exceptions.h"
#include "snapmaker_nozzle_offset.h"
#include "snapmaker_nozzle_properties.h"
#include "snapmaker_resume.h"
#include "snapmaker_screws_tilt.h"
#include "snapmaker_status_parse.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <lvgl.h>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace helix {

namespace {

/// The firmware's full load of @p head: heat, pick, feed, extrude and purge.
std::string load_head_gcode(int head) {
    return fmt::format("AUTO_FEEDING EXTRUDER={} LOAD=1", head);
}

/// The firmware's full unload of @p head, through the same state machine as a load.
std::string unload_head_gcode(int head) {
    return fmt::format("AUTO_FEEDING EXTRUDER={} UNLOAD=1", head);
}

/// About eight seconds of frames: long enough for a tag read, short enough that an insert no tag
/// vouches for is asked about.
constexpr int kSnapPendingInsertPasses = 8;

/// Short enough to parse as an index without overflowing.
[[nodiscard]] bool is_parsable_index(std::string_view digits) {
    return !digits.empty() && digits.size() < 10 &&
           std::all_of(digits.begin(), digits.end(),
                       [](unsigned char c) { return std::isdigit(c) != 0; });
}

// Snapmaker's SUB_TYPE product lines. A spool_name is one of them or the user's own text.
constexpr std::array<std::string_view, 8> kKnownSubTypes = {
    "Basic", "Matte", "SnapSpeed", "Silk", "Support", "HF", "95A", "95A HF"};

// The vendor whose spools the product lines above name.
constexpr std::string_view kProductLineVendor = "Snapmaker";

[[nodiscard]] bool is_known_subtype(const std::string& s) {
    for (const auto& st : kKnownSubTypes) {
        if (s == st) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_product_line_vendor(const std::string& brand) {
    return helix::text_io::equals_ignore_case(brand, kProductLineVendor);
}

// The families the firmware's table marks soft, plus TPE and the generic "Flex" names. Its
// end-of-print macro skips a soft head.
constexpr std::array<std::string_view, 6> kSoftFamilies = {"TPU", "TPE",  "PEBA",
                                                           "PVA", "FLEX", "FLEXIBLE"};

/// The material database's group for flexible filament.
constexpr std::string_view kSoftCompatGroup = "TPU";

/// Whether @p material is soft. The firmware's table has no row for a grade such as "TPU-85A", so
/// this asks the material database, then the family name when no letter follows it ("PVA+",
/// "TPU95A", not "TPUX").
[[nodiscard]] bool is_soft_material(std::string_view material) {
    if (const auto info = filament::find_material(material);
        info && info->compat_group && kSoftCompatGroup == info->compat_group) {
        return true;
    }
    return std::any_of(kSoftFamilies.begin(), kSoftFamilies.end(), [&](std::string_view f) {
        if (material.size() < f.size() ||
            !helix::text_io::equals_ignore_case(material.substr(0, f.size()), f)) {
            return false;
        }
        return material.size() == f.size() ||
               !std::isalpha(static_cast<unsigned char>(material[f.size()]));
    });
}

/// @p spool_name is a product line that @p brand cannot carry. An empty brand contradicts nothing.
[[nodiscard]] bool names_foreign_product_line(const std::string& spool_name,
                                              const std::string& brand) {
    return is_known_subtype(spool_name) && !brand.empty() && !is_product_line_vendor(brand);
}

/// The firmware's spelling of "nothing set" for a print_task_config string
/// field (filament_type, filament_vendor).
[[nodiscard]] bool is_unset_task_field(const std::string& value) {
    return value.empty() || value == "NONE";
}

/// @p value as SlotInfo carries it: an unset task field is an empty string,
/// never the literal.
[[nodiscard]] std::string task_field_value(const std::optional<std::string>& value) {
    return value.has_value() && !is_unset_task_field(*value) ? *value : std::string{};
}

/// Empty when the record's brand cannot carry the line: the firmware stores a placeholder SUB_TYPE
/// beside any other vendor's spool.
[[nodiscard]] std::string tag_spool_name(const helix::ams::Observation& record) {
    std::string line = record.product_name.value_or(std::string{});
    if (names_foreign_product_line(line, record.brand.value_or(std::string{}))) {
        line.clear();
    }
    return line;
}

/// Whether @p record says which spool the lane holds (a link, a brand or a
/// name), beyond the type and color it copies from the firmware.
[[nodiscard]] bool record_names_spool(const helix::ams::FilamentSlotOverride& record) {
    return has_tracked_spool(record) || !record.brand.empty() || !record.spool_name.empty();
}

/// The spool name the lane's tag states, or empty; never an echo of an edit.
[[nodiscard]] std::string tag_product_line(helix::ams::LaneId lane) {
    const std::optional<helix::ams::Observation> cache = helix::ams::lane_sources(lane).firmware;
    return cache.has_value() ? tag_spool_name(*cache) : std::string{};
}

// A channel_error token in the user's words. An unknown token is shown as it is.
[[nodiscard]] std::string friendly_channel_error(const std::string& token, helix::ui::LaneNoun noun,
                                                 int lane_index) {
    if (token == "no_filament") {
        // The lane is a bare prefix, not part of the sentence: the frame must
        // not agree with a noun that varies per locale and backend.
        return helix::ui::lane_label(noun, lane_index) + ": " +
               lv_tr("No filament. Load filament and retry.");
    }
    return token;
}

// A *_fail channel_state in the user's words: the firmware reports it apart from channel_error. @p
// lane_index is 0-based.
[[nodiscard]] std::string friendly_channel_state_fail(const std::string& state,
                                                      helix::ui::LaneNoun noun, int lane_index) {
    const std::string lane = helix::ui::lane_label(noun, lane_index) + ": ";
    if (state.rfind("unload_", 0) == 0) {
        return lane + lv_tr("Unload failed");
    }
    if (state.rfind("preload_", 0) == 0) {
        return lane + lv_tr("Preload failed");
    }
    // load_fail, manual_sta_*_fail, and any other feed failure.
    return lane + lv_tr("Load failed");
}

// The status line for a channel fault. A token with no wording of its own on a failed operation
// reads as that failure; the firmware's coded line that follows explains it.
[[nodiscard]] std::string channel_fault_detail(bool from_error_token, const std::string& error,
                                               const std::string& op_state,
                                               helix::ui::LaneNoun noun, int lane_index) {
    if (!from_error_token) {
        return friendly_channel_state_fail(op_state, noun, lane_index);
    }
    std::string text = friendly_channel_error(error, noun, lane_index);
    if (text == error && snapmaker::classify_channel_state(op_state).is_fail) {
        return friendly_channel_state_fail(op_state, noun, lane_index);
    }
    return text;
}

using snapmaker::ChannelStateInfo;
using snapmaker::classify_channel_state;

} // namespace

// Construction

nlohmann::json AmsBackendSnapmaker::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() != AmsType::SNAPMAKER) {
        return objects;
    }
    objects["filament_detect"] = nullptr;
    objects["filament_feed left"] = nullptr;
    objects["filament_feed right"] = nullptr;
    objects["print_task_config"] = nullptr;
    objects["machine_state_manager"] = nullptr;
    for (int i = 0; i < 4; ++i) {
        objects[fmt::format("filament_motion_sensor e{}_filament", i)] = nullptr;
    }
    // Each head's toolchanger state, merged by discovery onto the extruder's heater fields.
    for (const auto& name : hw.heaters()) {
        if (is_extruder_name(name))
            objects[name] = helix::json_util::string_array(
                {"state", "park_pin", "active_pin", "activating_move"});
    }
    // Klipper keeps the config's case in the object key, and Moonraker rejects the whole
    // subscription for one wrong name.
    const std::string batch_macro = hw.macro_config_name(helix::macro_patterns::AUTO_FEEDING_BATCH);
    if (!batch_macro.empty()) {
        objects[fmt::format("gcode_macro {}", batch_macro)] = nullptr;
    }
    // The head-to-feeder-channel map the Auto loading rows send to.
    const std::string feed_variable =
        hw.macro_config_name(snapmaker::feed_mode::kFeedVariableMacro);
    if (!feed_variable.empty()) {
        objects[fmt::format("gcode_macro {}", feed_variable)] = nullptr;
    }
    // ACE units hung off the heads (AmsBackendMultiAce reads it).
    if (multiace::present(hw)) {
        objects["ace"] = nullptr;
    }
    return objects;
}

AmsBackendSnapmaker::AmsBackendSnapmaker(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::SNAPMAKER;
    system_info_.type_name = "Snapmaker SnapSwap";
    system_info_.supports_bypass = false;
    system_info_.has_hardware_bypass_sensor = false;
    // The U1 has no cutter and forms no tip: an unload is heat and retract.
    system_info_.tip_method = TipMethod::NONE;

    AmsUnit unit;
    unit.unit_index = 0;
    unit.name = kUnitName;
    unit.display_name = kUnitName;
    unit.slot_count = kNumTools;
    unit.first_slot_global_index = 0;
    unit.connected = true;
    unit.topology = PathTopology::PARALLEL;

    for (int i = 0; i < kNumTools; i++) {
        SlotInfo slot;
        slot.slot_index = i;
        slot.global_index = i;
        slot.status = SlotStatus::UNKNOWN;
        slot.mapped_tool = i;
        // Klipper uses "extruder" for T0, "extruder1" for T1, etc.
        slot.extruder_name = (i == 0) ? "extruder" : fmt::format("extruder{}", i);
        unit.slots.push_back(slot);
    }

    system_info_.units.push_back(std::move(unit));
    system_info_.total_slots = kNumTools;

    // Which head holds which spool, always its own. Not the print's routing: get_tool_mapping().
    system_info_.tool_to_slot_map.reserve(kNumTools);
    for (int i = 0; i < kNumTools; i++) {
        system_info_.tool_to_slot_map.push_back(i);
    }

    spdlog::debug("[AMS Snapmaker] Backend created with {} tools", kNumTools);
}

// Lifecycle

void AmsBackendSnapmaker::set_discovery(const helix::PrinterDiscovery& discovery) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string macro =
        discovery.macro_config_name(helix::macro_patterns::AUTO_FEEDING_BATCH);
    use_batch_macro_ = !macro.empty();
    batch_macro_object_ = macro.empty() ? std::string{} : "gcode_macro " + macro;
    nozzle_offset_supported_ = snapmaker::nozzle_offset::supported(discovery);
    const std::string feed_variable =
        discovery.macro_config_name(snapmaker::feed_mode::kFeedVariableMacro);
    feed_variable_object_ = feed_variable.empty() ? std::string{} : "gcode_macro " + feed_variable;
    // The macro, not the [spoollink] config section: the backend is created from
    // the objects list, before the configfile is read.
    spoollink_ = discovery.has_macro("SET_SPOOL_ID");
    // The map belongs to the printer just discovered: its own macro frame
    // restates it, and until then a head takes the stock wiring.
    feed_channels_ = snapmaker::feed_mode::stock_channel_map();
}

void AmsBackendSnapmaker::before_disconnect() {
    bool nozzle_offset = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nozzle_offset = nozzle_offset_supported_;
    }
    if (nozzle_offset) {
        snapmaker::nozzle_offset::leave_live_run(client_);
    }
}

void AmsBackendSnapmaker::on_started() {
    // A run whose driver died leaves the heaters on. One this process owned is ended; another may
    // be some other screen's, so the user decides.
    bool nozzle_offset = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nozzle_offset = nozzle_offset_supported_;
    }
    if (nozzle_offset && client_) {
        snapmaker::nozzle_offset::reconcile_on_connect(*client_, [] {
            helix::ui::queue_update("AmsBackendSnapmaker::held_nozzle_offset_cal", [] {
                helix::publish_ui_request(
                    {helix::UiRequestKind::PromptEndHeldNozzleOffsetCalibration});
            });
        });
    }

    {
        // A frame that arrives before the records are read must not be judged against the last
        // session.
        std::lock_guard<std::mutex> lock(mutex_);
        tag_names_identity_.fill(std::nullopt);
        task_vendor_.fill(std::nullopt);
        task_official_.fill(std::nullopt);
        task_type_.fill(std::nullopt);
        task_color_.fill(std::nullopt);
        task_translucent_.fill(false);
        task_subtype_.fill(std::nullopt);
        task_spool_id_.fill(std::nullopt);
        spool_id_change_.fill(0);
        spool_edit_.fill(std::nullopt);
        card_uid_.fill({});
        card_spool_.fill(0);
        card_linked_past_.fill({});
        tag_readings_.clear();
        tag_firmware_.fill(std::nullopt);
        tag_has_card_.fill(std::nullopt);
        card_seen_.fill(false);
        // The first print state the connection reads decides whether the
        // per-print marks survive (apply_print_state_locked).
        print_state_.reset();
        main_state_.reset();
        action_code_.reset();
        record_restore_sent_.fill(false);
        record_restores_made_.fill(0);
        insert_since_declaration_.fill(false);
    }
    if (!api_)
        return;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A reconnect re-baselines the feed ports: an insert pending from
        // before it is judged against nothing this session has seen.
        pending_insert_passes_.fill(0);
        insert_verdict_.fill(InsertIdentity::NotRead);
        feed_presence_seen_.fill(false);
        hand_fed_head_.fill(false);
        port_emptied_since_load_.fill(false);
        switch_was_raised_.fill(false);
    }
    open_lane_record_store("snapmaker");
}

void AmsBackendSnapmaker::on_lane_records_read_locked() {
    helix::ams::bind_fingerprint_persistence(rfid_tracker_, override_store_, overrides_);
}

// State Queries

namespace {
/// What each step projects to, by classify_channel_state()'s phase. Home and Select read as the
/// direction. The step model and the published action both read this.
std::optional<AmsAction> u1_step_action(bool unload, int phase) {
    static constexpr std::array kLoad{AmsAction::LOADING, AmsAction::LOADING, AmsAction::LOADING,
                                      AmsAction::HEATING, AmsAction::LOADING, AmsAction::PURGING};
    static constexpr std::array kUnload{AmsAction::UNLOADING, AmsAction::UNLOADING,
                                        AmsAction::HEATING, AmsAction::UNLOADING};
    const int count = static_cast<int>(unload ? kUnload.size() : kLoad.size());
    if (phase < 0 || phase >= count) {
        return std::nullopt;
    }
    return unload ? kUnload[static_cast<size_t>(phase)] : kLoad[static_cast<size_t>(phase)];
}

/// The batch progress line's verb in the current language.
std::string batch_direction_label(bool load) {
    return load ? lv_tr("Load") : lv_tr("Unload");
}

/// "Load 2 of 4": the head now in progress, from the plan's translated words.
std::string batch_progress_text(const AmsBackendSnapmaker::BatchPlan& plan) {
    return fmt::format("{} {} {} {}", plan.direction_label, plan.cursor + 1, plan.of_label,
                       plan.heads.size());
}
} // namespace

void AmsBackendSnapmaker::refresh_translated_texts() {
    AmsEngineBackend::refresh_translated_texts();
    std::lock_guard<std::mutex> lock(mutex_);
    if (batch_.active) {
        const bool shown = system_info_.operation_detail == batch_progress_text(batch_);
        batch_.direction_label = batch_direction_label(batch_.load);
        batch_.of_label = lv_tr("of");
        if (shown) {
            system_info_.operation_detail = batch_progress_text(batch_);
        }
    }
    if (!channel_fault_text_ || system_info_.operation_detail != channel_fault_text_->shown) {
        channel_fault_text_.reset();
        return;
    }
    ChannelFaultText& text = *channel_fault_text_;
    text.shown = channel_fault_detail(text.from_error_token, text.error, text.op_state,
                                      helix::lane_noun_for(*this, text.lane), text.lane);
    system_info_.operation_detail = text.shown;
}

std::optional<AmsAction> AmsBackendSnapmaker::step_action_locked() const {
    // system_info_.action holds the operation's direction; the step under way
    // is what gets published.
    return u1_step_action(system_info_.action == AmsAction::UNLOADING,
                          system_info_.operation_phase);
}

OperationStepModel AmsBackendSnapmaker::get_operation_step_model(StepOperationType op) const {
    // Each phase_id is the one classify_channel_state() gives for its direction:
    // FILAMENT_BACKEND_SNAPMAKER_U1.md, "The channel_state Feed Machine".
    const bool unload = (op == StepOperationType::UNLOAD);
    OperationStepModel model;
    model.steps.push_back({lv_tr("Home"), 0});
    model.steps.push_back({lv_tr("Select"), 1});
    if (unload) {
        model.steps.push_back({lv_tr("Heat nozzle"), 2, false, /*live_temp=*/true});
        model.steps.push_back({lv_tr("Retract"), 3});
    } else {
        model.steps.push_back({lv_tr("Feed filament"), 2});
        model.steps.push_back({lv_tr("Heat nozzle"), 3, false, /*live_temp=*/true});
        model.steps.push_back({lv_tr("Extrude"), 4});
        model.steps.push_back({lv_tr("Purge"), 5});
    }
    for (int i = 0; i < static_cast<int>(model.steps.size()); ++i) {
        model.steps[static_cast<size_t>(i)].coarse = u1_step_action(unload, i);
    }
    return model;
}

lv_subject_t* AmsBackendSnapmaker::get_operation_step_index_subject(StepOperationType /*op*/) {
    return AmsState::instance().get_ams_operation_phase_subject();
}

// Path Visualization

PathSegment AmsBackendSnapmaker::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // The system path is the mounted tool's own lane: nothing without a tool.
    return slot_segment_locked(system_info_.current_tool);
}

PathSegment AmsBackendSnapmaker::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_segment_locked(slot_index);
}

PathSegment AmsBackendSnapmaker::slot_segment_locked(int i) const {
    if (i < 0 || i >= kNumTools || !system_info_.get_slot_global(i))
        return PathSegment::NONE;

    // Loaded or parked, filament in the toolhead draws to the nozzle.
    if (head_loaded_locked(i) || parked_in_toolhead_locked(i))
        return PathSegment::NOZZLE;

    // The feeder's port sensor is the lane's entry sensor: filament it alone
    // sees is at the top of the tube, not threaded toward the toolhead.
    if (port_sensor_filament_present_[i])
        return PathSegment::PREP;

    // A toolhead switch that has not reported keeps its "no runout" default,
    // which draws the tube to the toolhead sensor but not past it.
    if (sensor_filament_present_[i])
        return PathSegment::OUTPUT;
    return PathSegment::NONE;
}

bool AmsBackendSnapmaker::slot_has_prep_sensor(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_index >= 0 && slot_index < kNumTools && !head_is_upstream_fed_locked(slot_index);
}

bool AmsBackendSnapmaker::feeder_refilled(int head) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return head >= 0 && head < kNumTools && port_emptied_since_load_[head] &&
           port_sensor_filament_present_[head];
}

helix::RunoutReload AmsBackendSnapmaker::runout_reload(int head) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (head < 0 || head >= kNumTools) {
        return RunoutReload::OnResume;
    }
    if (loads_by_hand_locked(head)) {
        return RunoutReload::ByHand;
    }
    return resume_may_refeed_locked(head) && !channel_snapshots_[head].sensor_off
               ? RunoutReload::OnResume
               : RunoutReload::Load;
}

std::optional<bool> AmsBackendSnapmaker::slot_insert_presence(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools || !feed_presence_seen_[slot_index] ||
        head_is_upstream_fed_locked(slot_index))
        return std::nullopt;
    return port_sensor_filament_present_[slot_index];
}

InsertIdentity AmsBackendSnapmaker::slot_insert_identity(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools)
        return InsertIdentity::NotRead;
    if (pending_insert_passes_[slot_index] > 0)
        return InsertIdentity::Pending;
    return insert_verdict_[slot_index];
}

PathSegment AmsBackendSnapmaker::infer_error_segment() const {
    return PathSegment::NONE;
}

// Filament Operations

AmsError AmsBackendSnapmaker::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    switch (want.kind) {
    case JobKind::Load:
        // FEED_AUTO answers OK and does nothing for a head it will not feed, so the reasons it
        // has are given here.
        switch (const auto eligibility = slot_op_eligibility_locked(want.target, /*load=*/true)) {
        case FilamentOpEligibility::FeederUnavailable:
            if (auto_load_off(channel_snapshots_[static_cast<size_t>(want.target)])) {
                return AmsErrorHelper::slot_ineligible(
                    helix::lane_noun_for(*this, want.target), want.target,
                    TR_NOOP("Auto loading is off; turn it on under Print Behavior"));
            }
            [[fallthrough]];
        case FilamentOpEligibility::AlreadyLoaded:
        case FilamentOpEligibility::SensorDisabled:
            return AmsErrorHelper::slot_ineligible(helix::lane_noun_for(*this, want.target),
                                                   want.target,
                                                   filament_op_eligibility_reason(eligibility));
        default:
            break;
        }
        fill_feed_plan(plan, load_head_gcode(want.target), /*load=*/true, want.target);
        break;
    case JobKind::Unload: {
        const int head = want.target < 0 ? system_info_.current_slot : want.target;
        // With no head known, the bare leaf macro unloads the one picked up rather than a guess.
        fill_feed_plan(plan, head < 0 ? "INNER_FILAMENT_UNLOAD" : unload_head_gcode(head),
                       /*load=*/false, head);
        break;
    }
    case JobKind::LoadBatch:
    case JobKind::UnloadBatch: {
        const bool load = want.kind == JobKind::LoadBatch;
        // The script's answer can beat the last head's frame, and the firmware refuses a second
        // ACTION=START until then.
        if (batch_.active) {
            return AmsErrorHelper::busy(
                ams_action_to_string(batch_.load ? AmsAction::LOADING : AmsAction::UNLOADING));
        }
        fill_feed_plan(plan, batch_feed_gcode(want.slots, load, use_batch_macro_), load,
                       want.slots.front());
        plan.done_event = nullptr;
        plan.operations = static_cast<int>(want.slots.size());
        break;
    }
    case JobKind::Select:
    case JobKind::ChangeTool:
        if (AmsError bad = validate_slot_index_locked(want.target); !bad.success()) {
            return bad;
        }
        // HEAD_LABEL_OK: Snapmaker's tools are its heads; T<n> mounts head n
        plan.gcode = fmt::format("T{}", want.target);
        plan.target_slot = want.target;
        plan.refusal_report = RefusalReport::Console;
        break;
    case JobKind::Park:
        if (system_info_.current_tool < 0) {
            return AmsErrorHelper::not_loaded();
        }
        plan.gcode = "PARK_EXTRUDER";
        plan.refusal_report = RefusalReport::Console;
        break;
    default:
        return not_offered(want);
    }
    return AmsErrorHelper::success();
}

void AmsBackendSnapmaker::fill_feed_plan(JobPlan& plan, std::string gcode, bool load,
                                         int slot_index) {
    plan.gcode = std::move(gcode);
    plan.action = load ? AmsAction::LOADING : AmsAction::UNLOADING;
    plan.target_slot = slot_index;
    plan.done_event = load ? kEventLoadComplete : kEventUnloadComplete;
    plan.firmware_phases = true;
    plan.firmware_ends = true;
    plan.refusal_report = RefusalReport::Console;
}

void AmsBackendSnapmaker::on_job_started_locked(const JobRequest& want, const JobPlan& /*plan*/) {
    // A failed channel keeps its state until the next feed, which this is.
    if (job_.reported() == AmsAction::ERROR) {
        job_.report(AmsAction::IDLE);
    }
    if (want.kind == JobKind::LoadBatch || want.kind == JobKind::UnloadBatch) {
        const bool load = want.kind == JobKind::LoadBatch;
        batch_ = BatchPlan{want.slots,      load,
                           /*cursor=*/0,
                           /*active=*/true, batch_direction_label(load),
                           lv_tr("of")};
    }
}

void AmsBackendSnapmaker::on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) {
    // Set ahead of the send: the old head docks before the new one reports.
    pending_tool_ = want.kind == JobKind::Park ? -1 : plan.target_slot;
    pending_until_ = std::chrono::steady_clock::now() + kToolChangeWindow;
}

JobVerdict AmsBackendSnapmaker::judge_job_locked(const JobPlan& /*plan*/, JobOutcome /*outcome*/) {
    // A failed channel already shows its own words, which stay.
    return job_.reported() == AmsAction::ERROR ? JobVerdict{JobVerdict::Kind::Failed, {}}
                                               : JobVerdict{};
}

void AmsBackendSnapmaker::on_job_ended_locked(JobKind kind, const JobPlan& plan,
                                              JobOutcome outcome) {
    if (outcome == JobOutcome::Ran) {
        return;
    }
    if (plan.action == AmsAction::IDLE) {
        if (plan.target_slot >= 0 && plan.target_slot == pending_tool_ &&
            outcome != JobOutcome::Unanswered) {
            pending_tool_ = -1;
        }
        return;
    }
    int head = fed_head_locked(plan.target_slot);
    if (kind == JobKind::Load && plan.action == AmsAction::LOADING) {
        mark_load_unconfirmed_locked(head, "the load's command did not succeed");
    }
    // A batch whose heads all finished has nothing left to end: ACTION=END then would put back
    // the targets of its START over whatever was heated since.
    if (batch_.active) {
        head = batch_.heads[batch_.cursor];
        spdlog::warn("{} batch script failed at head {}: clearing the firmware batch interlock",
                     backend_log_tag(), head);
        forget_batch_locked();
        lifetime_.token().defer("AmsBackendSnapmaker::end_batch", [this] { end_firmware_batch(); });
    }
    if (outcome != JobOutcome::NotSent) {
        cool_head_later(head);
    }
}

void AmsBackendSnapmaker::cool_head_later(int head) {
    if (head >= 0 && head < kNumTools) {
        PostOpCooldownManager::instance().schedule(helix::extruder_name_for_tool(head));
    }
}

bool AmsBackendSnapmaker::unload_heats_hotend(int slot_index) const {
    if (slot_index < 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        slot_index = system_info_.current_slot;
    }
    // No slot means the bare leaf macro, which does not heat.
    return slot_index >= 0 && supports_auto_heat_on_unload();
}

std::string AmsBackendSnapmaker::batch_feed_gcode(const std::vector<int>& slots, bool load,
                                                  bool use_batch_macro) {
    const char* dir = load ? "LOAD=1" : "UNLOAD=1";
    if (!use_batch_macro) {
        std::string chain;
        for (int slot : slots) {
            if (!chain.empty()) {
                chain += '\n';
            }
            chain += fmt::format("AUTO_FEEDING EXTRUDER={} {}", slot, dir);
        }
        return chain;
    }

    // START saves every hotend target and raises the `doing` interlock, which refuses a print
    // start; END restores or zeroes the targets and clears it. NEXT_EXTRUDER is the head to
    // preheat meanwhile.
    std::string chain = "AUTO_FEEDING_BATCH ACTION=START";
    for (size_t i = 0; i < slots.size(); ++i) {
        chain += fmt::format("\nAUTO_FEEDING_BATCH ACTION=DOING EXTRUDER={} {}", slots[i], dir);
        if (i + 1 < slots.size()) {
            chain += fmt::format(" NEXT_EXTRUDER={}", slots[i + 1]);
        }
    }
    chain += '\n';
    chain += batch_feeding::kEndGcode;
    return chain;
}

AmsBackendSnapmaker::BatchPlan AmsBackendSnapmaker::batch_plan() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return batch_;
}

void AmsBackendSnapmaker::end_firmware_batch() {
    bool use_batch_macro;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        use_batch_macro = use_batch_macro_;
    }
    if (!use_batch_macro) {
        return; // no interlock exists on this firmware
    }
    execute_gcode(batch_feeding::kEndGcode);
}

bool AmsBackendSnapmaker::can_unload_from_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    const auto* slot = system_info_.get_slot_global(slot_index);
    if (!slot || !slot->is_present()) {
        return false;
    }
    // Loaded to the nozzle: the channel_state latch. See the header note.
    return head_loaded_locked(slot_index);
}

const std::string& AmsBackendSnapmaker::channel_state_locked(int head) const {
    static const std::string kNone;
    if (head < 0 || head >= kNumTools) {
        return kNone;
    }
    return channel_snapshots_[static_cast<size_t>(head)].state;
}

std::optional<bool> AmsBackendSnapmaker::at_extruder_locked(int head) const {
    if (head < 0 || head >= kNumTools) {
        return std::nullopt;
    }
    return channel_snapshots_[static_cast<size_t>(head)].at_extruder;
}

bool AmsBackendSnapmaker::slot_has_filament_at_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    // channel_state latch, NOT the toolhead switch; see the header note.
    return head_loaded_locked(slot_index);
}

std::optional<bool> AmsBackendSnapmaker::head_has_filament(int head) const {
    if (head < 0 || head >= kNumTools) {
        return std::nullopt;
    }
    return can_unload_from_toolhead(head) || slot_filament_parked_in_toolhead(head);
}

bool AmsBackendSnapmaker::slot_filament_parked_in_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    return parked_in_toolhead_locked(slot_index) || load_failed_into_head_locked(slot_index);
}

bool AmsBackendSnapmaker::slot_is_actively_loaded(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    const auto* slot = system_info_.get_slot_global(slot_index);
    return slot && slot->status == SlotStatus::LOADED;
}

AmsBackendSnapmaker::ChannelSnapshot AmsBackendSnapmaker::channel_snapshot(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return {};
    }
    return channel_snapshots_[slot_index];
}

HeadFilamentOps AmsBackendSnapmaker::head_filament_ops(int head) const {
    HeadFilamentOps ops = AmsBackend::head_filament_ops(head);
    if (head < 0 || head >= kNumTools) {
        return ops;
    }
    const ChannelSnapshot snap = channel_snapshot(head);
    bool fed_past_feeder = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fed_past_feeder = hand_fed_head_[head];
    }
    if (!feeder_absent(snap) && !fed_past_feeder) {
        return ops;
    }
    ops.load = FilamentOpSupport::Manual;
    if (auto_load_off(snap)) {
        ops.load_reason = lv_tr("Auto loading is off for this toolhead. Turn it on under Print "
                                "Behavior, or load the filament by hand.");
    } else if (feeder_absent(snap)) {
        ops.load_reason =
            lv_tr("This toolhead has no automatic feeder. Load the filament by hand.");
    } else {
        ops.load_reason = lv_tr("The filament went into the toolhead past its feeder. Load it by "
                                "hand.");
    }
    ops.guided_hand_load = true;
    return ops;
}

AmsBackend::FilamentOpEligibility AmsBackendSnapmaker::slot_op_eligibility(int slot_index,
                                                                           bool load) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_op_eligibility_locked(slot_index, load);
}

AmsBackend::FilamentOpEligibility AmsBackendSnapmaker::slot_op_eligibility_locked(int slot_index,
                                                                                  bool load) const {
    using E = FilamentOpEligibility;
    if (slot_index < 0 || slot_index >= kNumTools) {
        return E::Busy;
    }
    const ChannelSnapshot& snap = channel_snapshots_[static_cast<size_t>(slot_index)];

    if (channel_error_is_fault(snap.error)) {
        return E::Error;
    }
    // Before the settled-state test: an idle empty lane reports "none" or "inited".
    if (!snap.filament_detected) {
        return E::Empty;
    }
    // Any other state is mid-operation or unknown. A head stays at manual_sta_finish after a hand
    // feed until its next operation.
    const bool settled = snap.state == "wait_insert" || snap.state == "preload_finish" ||
                         snap.state == "load_finish" || snap.state == "unload_finish" ||
                         snap.state == "manual_sta_finish";
    if (!settled) {
        return E::Busy;
    }
    const bool loaded = snap.state == "load_finish";
    if (load && loaded) {
        return E::AlreadyLoaded;
    }
    if (!load && !loaded && !parked_in_toolhead_locked(slot_index) &&
        !load_failed_into_head_locked(slot_index)) {
        return E::NotLoaded;
    }
    // Eligible on state; now the feeder has to be able to act.
    if (!snap.module_exist || snap.disable_auto) {
        return E::FeederUnavailable;
    }
    if (load && !snap.sensor_enabled) {
        return E::SensorDisabled;
    }
    return E::Eligible;
}

void AmsBackendSnapmaker::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        channel_snapshots_ = {};
        preload_in_flight_ = {};
        unload_in_flight_ = {};
        forget_batch_locked();
    }
    AmsEngineBackend::on_klipper_restarted();
}

void AmsBackendSnapmaker::on_stopped() {
    AmsEngineBackend::on_stopped();
    std::lock_guard<std::mutex> lock(mutex_);
    forget_batch_locked();
}

// Resume Preparation

// Resume Preparation
AmsBackendSnapmaker::~AmsBackendSnapmaker() = default;

void AmsBackendSnapmaker::prepare_for_resume(int slot_index, ResumeReadyCallback on_ready) {
    // Resolve target slot. Caller passes -1 when they don't know which tool
    // is active — fall back to system_info_.current_tool.
    int slot = slot_index;
    bool sensor_present = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slot < 0) {
            slot = system_info_.current_slot;
        }
        if (slot >= 0 && slot < kNumTools) {
            // A sensor the user turned off reports no runout, so its reading holds nothing back.
            sensor_present = sensor_filament_present_[slot] || channel_snapshots_[slot].sensor_off;
        }
    }

    // Every path classifies the pause first: a Terminal one writes nothing (#991).
    helix::PauseSignals sig;
    sig.exception_id = get_printer_state().print_state().get_print_exception_id();
    sig.exception_code = get_printer_state().print_state().get_print_exception_code();
    // The firmware's own pauses give the reason in exception.message, not print_stats.message.
    sig.message = get_printer_state().print_state().get_print_exception_message();
    if (sig.message.empty()) {
        sig.message =
            lv_subject_get_string(get_printer_state().print_state().get_print_message_subject());
    }
    sig.sdcard_active = get_printer_state().print_state().is_sdcard_active();
    sig.runout_tripped = !sensor_present;
    if (helix::classify_pause(sig, helix::snapmaker_terminal_matchers()) ==
        helix::PauseCause::Terminal) {
        spdlog::warn("{} prepare_for_resume: classified Terminal — surfacing restart UX",
                     backend_log_tag());
        if (on_ready) {
            // snapmaker_terminal_matchers() currently recognizes one terminal
            // cause (dirty bed), so a single fixed reason covers every match.
            on_ready(AmsErrorHelper::resume_requires_restart(
                "classify_pause: Terminal",
                lv_tr("The bed was reported dirty, so this print cannot resume.")));
        }
        return;
    }

    // A feed still moving on the head (started from the printer's own screen, say): RESUME would
    // extrude into it, and a refeed would race it.
    if (slot >= 0 && slot < kNumTools) {
        ChannelSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = channel_snapshots_[slot];
        }
        if (feeder_serves_head(snap) && helix::snapmaker::channel_state_in_progress(snap.state)) {
            spdlog::warn("{} prepare_for_resume: tool {} feeder is mid-operation ('{}') — "
                         "refusing RESUME",
                         backend_log_tag(), slot, snap.state);
            if (on_ready) {
                on_ready(AmsErrorHelper::busy(snap.state));
            }
            return;
        }
    }

    // The switch cannot vouch for a failed load. Resume retries it on the head it resumes on; any
    // other head has to be loaded first, or loading it would leave it picked up when RESUME runs.
    // A head fed past its feeder never reaches load_finish.
    int unconfirmed = -1;
    bool may_refeed = false;
    bool hand_fed = false;
    bool feeder_empty = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hand_fed = slot >= 0 && slot < kNumTools && loads_by_hand_locked(slot);
        if (hand_fed && sensor_filament_present_[slot]) {
            load_unconfirmed_[slot] = false;
        }
        unconfirmed = unconfirmed_load_head_locked(slot);
        may_refeed = slot >= 0 && slot < kNumTools && !hand_fed && resume_may_refeed_locked(slot);
        feeder_empty = may_refeed && feeder_serves_head(channel_snapshots_[slot]) &&
                       channel_snapshots_[slot].sensor_enabled && feed_presence_seen_[slot] &&
                       !port_sensor_filament_present_[slot];
    }
    if (feeder_empty && !sensor_present) {
        // FEED_AUTO answers a PRINTING=1 load OK without feeding while the port is empty.
        spdlog::warn("{} prepare_for_resume: tool {} ran out and its feeder is empty — refusing "
                     "RESUME",
                     backend_log_tag(), slot);
        if (on_ready) {
            on_ready(AmsError(
                AmsResult::COMMAND_FAILED, "runout: feeder empty",
                helix::ui::tool_label_in_form(tool_noun(), display_tool_number_style(),
                                              // HEAD_LABEL_OK: Snapmaker's tools are its heads
                                              helix::ui::tool_label(slot), slot,
                                              helix::ui::ToolLabelForm::Full) +
                    ": " + lv_tr("Filament runout"),
                fmt::format(
                    fmt::runtime(lv_tr("Push new filament into {}, then tap Resume.")),
                    AmsErrorHelper::position_label(helix::lane_noun_for(*this, slot), slot))));
        }
        return;
    }
    if (unconfirmed >= 0 && unconfirmed == slot && may_refeed) {
        spdlog::warn("{} prepare_for_resume: tool {} last load unconfirmed — retrying it "
                     "before RESUME",
                     backend_log_tag(), slot);
        run_runout_refeed(slot, std::move(on_ready));
        return;
    }
    if (unconfirmed >= 0) {
        spdlog::warn("{} prepare_for_resume: tool {} last load unconfirmed — refusing RESUME "
                     "on tool {}",
                     backend_log_tag(), unconfirmed, slot);
        if (on_ready) {
            on_ready(unconfirmed_load_error(unconfirmed, "load unconfirmed, not refed here",
                                            /*retry_on_resume=*/false));
        }
        return;
    }

    if (slot >= 0 && slot < kNumTools && !sensor_present) {
        // No record repair after a runout: the user may have loaded a different spool. The
        // firmware's refusal and classify_error() answer there.
        if (!may_refeed) {
            spdlog::warn("{} prepare_for_resume: tool {} ran out and this backend does not "
                         "refeed it — refusing RESUME",
                         backend_log_tag(), slot);
            if (on_ready) {
                on_ready(
                    AmsError(AmsResult::COMMAND_FAILED, "runout: refeed left to the user",
                             helix::ui::tool_label_in_form(tool_noun(), display_tool_number_style(),
                                                           helix::ui::tool_label(slot), slot,
                                                           helix::ui::ToolLabelForm::Full) +
                                 ": " + lv_tr("Filament runout"),
                             hand_fed ? lv_tr("Push filament into the toolhead by hand, then tap "
                                              "Resume.")
                                      : lv_tr("Load it in the filament panel, then tap Resume.")));
            }
            return;
        }
        run_runout_refeed(slot, std::move(on_ready));
        return;
    }

    if (slot >= 0 && slot < kNumTools) {
        ChannelSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = channel_snapshots_[slot];
        }
        // The motion sensor reads present partway through a load that then fails, and RESUME would
        // extrude into that jam, so the feeder's failure outranks it.
        if (!hand_fed && feeder_serves_head(snap) && feed_failure_reported(snap)) {
            spdlog::warn("{} prepare_for_resume: tool {} sensor reads present but the feeder "
                         "reads '{}' (error '{}') — {} before RESUME",
                         backend_log_tag(), slot, snap.state, snap.error,
                         may_refeed ? "loading" : "refusing");
            if (may_refeed) {
                run_runout_refeed(slot, std::move(on_ready));
            } else if (on_ready) {
                on_ready(unconfirmed_load_error(slot, "feeder has not confirmed a load",
                                                /*retry_on_resume=*/false));
            }
            return;
        }
    }

    if (slot < 0 || slot >= kNumTools) {
        spdlog::debug("{} prepare_for_resume: no active tool", backend_log_tag());
    } else {
        // Klipper's motion sensor reads filament — RESUME can clear its own
        // exception once extrusion resumes.
        spdlog::info("{} prepare_for_resume: tool {} sensor reports filament present, "
                     "skipping recovery",
                     backend_log_tag(), slot);
    }
    // The firmware refuses RESUME for a used head whose record names no type: a spool with no tag
    // whose material was set only here. A write is allowed while paused.
    std::vector<std::pair<int, std::string>> repairs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        repairs = resume_record_repairs_locked(slot);
    }
    send_resume_repairs_then(std::move(repairs), [on_ready]() {
        if (on_ready) {
            on_ready(AmsErrorHelper::success());
        }
    });
}

void AmsBackendSnapmaker::run_runout_refeed(int slot, ResumeReadyCallback on_ready) {
    // RESUME's own feed is gated on extruders_used, frozen during a print, so a plain RESUME
    // pauses again at once. AUTO_FEEDING has no such gate, homes, heats and flushes by itself,
    // returns early when loaded, and blocks until load_finish or raises (#991). Leave the runout
    // sensor on: FEED_AUTO needs it.
    if (!api_) {
        spdlog::warn("{} prepare_for_resume: IMoonrakerAPI unavailable", backend_log_tag());
        if (on_ready) {
            on_ready(AmsErrorHelper::not_connected("IMoonrakerAPI unavailable"));
        }
        return;
    }
    {
        // One refeed at a time: a second Resume tap while one runs would send a
        // second AUTO_FEEDING and leave the first caller unanswered.
        std::lock_guard<std::mutex> lock(mutex_);
        if (refeed_in_flight_) {
            spdlog::warn("{} prepare_for_resume: tool {} refeed already running", backend_log_tag(),
                         slot);
            if (on_ready) {
                on_ready(AmsErrorHelper::busy("refeed"));
            }
            return;
        }
        refeed_in_flight_ = true;
    }

    std::string chain = fmt::format("AUTO_FEEDING EXTRUDER={0} LOAD=1 PRINTING=1", slot);
    spdlog::info("{} prepare_for_resume: tool {} runout latched — driving AMS load "
                 "(AUTO_FEEDING) before RESUME",
                 backend_log_tag(), slot);

    // The refeed takes about 86 s under a spinner with no text.
    publish_notice({NoticeSeverity::INFO, lv_tr("Refeeding filament — this may take a minute"),
                    /*duration_ms=*/8000});

    auto tok = lifetime_.token();
    const char* tag = backend_log_tag();
    IMoonrakerAPI* api_ptr = api_;
    api_ptr->execute_gcode(
        chain,
        [this, tok, on_ready, tag, slot]() mutable {
            // IMoonrakerAPI callbacks fire on the libhv WebSocket thread; defer to
            // main so on_ready (and the backstop arm) run on the UI thread.
            tok.defer("AmsBackendSnapmaker::prepare_for_resume.ok",
                      [this, cb = std::move(on_ready), slot]() mutable {
                          await_refeed_outcome(slot, std::move(cb));
                      });
        },
        [this, tok, on_ready, tag, slot](const MoonrakerError& err) mutable {
            std::string msg = err.message;
            tok.defer("AmsBackendSnapmaker::prepare_for_resume.err", [this,
                                                                      cb = std::move(on_ready), tag,
                                                                      slot, msg]() {
                spdlog::error("{} prepare_for_resume: tool {} AMS load failed: {}", tag, slot, msg);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    mark_load_unconfirmed_locked(slot, msg);
                    refeed_in_flight_ = false;
                }
                // The text names the head: the firmware's spells it with a 0-based extruder name.
                if (cb) {
                    cb(unconfirmed_load_error(slot, "prepare_for_resume AMS load failed: " + msg));
                }
            });
        },
        // AUTO_FEEDING heats from cold + feeds + flushes; measured ~86s live, so
        // give generous headroom.
        /*timeout_ms=*/150000,
        /*silent=*/true);
}

void AmsBackendSnapmaker::mark_load_unconfirmed_locked(int head, std::string_view why) {
    if (head < 0 || head >= kNumTools) {
        return;
    }
    // A state no frame has named yet could be a print; only a known idle
    // printer has no Resume to hold.
    if (print_state_ && !print_in_progress_locked()) {
        return;
    }
    if (!load_unconfirmed_[head]) {
        spdlog::warn("{} tool {} load unconfirmed ({}); Resume waits for load_finish",
                     backend_log_tag(), head, why);
    }
    load_unconfirmed_[head] = true;
}

int AmsBackendSnapmaker::unconfirmed_load_head_locked(int preferred) const {
    if (preferred >= 0 && preferred < kNumTools && load_unconfirmed_[preferred]) {
        return preferred;
    }
    // Another head holds Resume only when the print is known to use it.
    for (int head = 0; head < kNumTools; ++head) {
        if (load_unconfirmed_[head] && static_cast<size_t>(head) < extruders_used_.size() &&
            extruders_used_[static_cast<size_t>(head)]) {
            return head;
        }
    }
    return -1;
}

void AmsBackendSnapmaker::await_refeed_outcome(int slot, ResumeReadyCallback on_ready) {
    bool wait = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wait = !feeder_reports_loaded(channel_snapshots_[slot]);
        if (wait) {
            // The status frame naming load_finish can trail the command's
            // answer; the head's next settled frame, or the timeout, decides.
            refeed_wait_ = RefeedWait{slot, std::move(on_ready)};
        }
    }
    if (!wait) {
        settle_refeed(slot, std::move(on_ready));
        return;
    }
    // The guard cancels the timer when the backend is destroyed.
    refeed_wait_timer_.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<AmsBackendSnapmaker*>(lv_timer_get_user_data(timer));
            self->finish_refeed_wait();
        },
        static_cast<uint32_t>(kRefeedFrameWait.count()), this));
    lv_timer_set_repeat_count(refeed_wait_timer_.get(), 1);
}

void AmsBackendSnapmaker::finish_refeed_wait() {
    std::optional<RefeedWait> wait;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wait.swap(refeed_wait_);
    }
    // Cancelling is safe from inside the timer's own callback.
    refeed_wait_timer_.reset();
    if (wait) {
        settle_refeed(wait->slot, std::move(wait->on_ready));
    }
}

void AmsBackendSnapmaker::settle_refeed(int slot, ResumeReadyCallback on_ready) {
    bool confirmed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        confirmed = feeder_reports_loaded(channel_snapshots_[slot]);
        refeed_in_flight_ = false;
        if (confirmed) {
            load_unconfirmed_[slot] = false;
        } else {
            mark_load_unconfirmed_locked(slot, "no load_finish after OK");
        }
    }
    if (!confirmed) {
        spdlog::error("{} prepare_for_resume: tool {} AUTO_FEEDING answered OK but the feeder "
                      "never reported load_finish",
                      backend_log_tag(), slot);
        if (on_ready) {
            on_ready(unconfirmed_load_error(slot, "prepare_for_resume AMS load unconfirmed"));
        }
        return;
    }
    spdlog::info("{} prepare_for_resume: tool {} AMS load complete (load_finish)",
                 backend_log_tag(), slot);
    if (on_ready) {
        on_ready(AmsErrorHelper::success());
    }
}

AmsError AmsBackendSnapmaker::unconfirmed_load_error(int head, std::string technical,
                                                     bool retry_on_resume) const {
    const std::string tool = helix::ui::tool_label_in_form(
        tool_noun(), display_tool_number_style(),
        // HEAD_LABEL_OK: Snapmaker's tools are its heads, so the tool number names the head
        helix::ui::tool_label(head), head, helix::ui::ToolLabelForm::Full);
    return AmsError(
        AmsResult::COMMAND_FAILED, std::move(technical),
        fmt::format(fmt::runtime(lv_tr("{} didn't load. Check that its hotend is seated and do a "
                                       "test extrude before resuming.")),
                    tool),
        retry_on_resume
            ? fmt::format(fmt::runtime(lv_tr("Tap Resume to try the load again from {}.")),
                          AmsErrorHelper::position_label(helix::lane_noun_for(*this, head), head))
            : std::string(lv_tr("Load it in the filament panel, then tap Resume.")));
}

bool AmsBackendSnapmaker::print_in_progress_locked() const {
    return print_state_ && (*print_state_ == "printing" || *print_state_ == "paused");
}

void AmsBackendSnapmaker::apply_print_state_locked(const std::string& state) {
    const bool had_state = print_state_.has_value();
    const bool was_in_progress = print_in_progress_locked();
    print_state_ = state;
    const bool in_progress = print_in_progress_locked();
    // A load's outcome and the used-heads check belong to one print. A reconnect mid-print keeps
    // them; one that finds no print forgets them.
    if ((had_state && was_in_progress != in_progress) || (!had_state && !in_progress)) {
        load_unconfirmed_.fill(false);
        used_heads_checked_ = false;
        awaiting_restart_file_ = false;
        ++print_generation_;
    }
}

void AmsBackendSnapmaker::note_print_start_from_here() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (print_in_progress_locked()) {
        load_unconfirmed_.fill(false);
        used_heads_checked_ = false;
        awaiting_restart_file_ = true;
        ++print_generation_;
    }
}

bool AmsBackendSnapmaker::used_heads_check_due_locked(bool frame_names_state,
                                                      bool frame_names_file) {
    // After a restart that never left the print, frames of the canceled print can still read
    // printing, so only the new file's name arms the check.
    const bool names_this_print =
        awaiting_restart_file_ ? frame_names_file : (frame_names_state || frame_names_file);
    if (used_heads_checked_ || !names_this_print || !print_state_ || *print_state_ != "printing") {
        return false;
    }
    awaiting_restart_file_ = false;
    used_heads_checked_ = true;
    return true;
}

std::set<int> AmsBackendSnapmaker::heads_for_tools_locked(const std::set<int>& tools) const {
    const std::vector<int> task_map = task_routing(extruders_used_, extruder_map_table_);
    const helix::FirmwareRouting routing = default_routing();
    std::set<int> heads;
    for (int tool : tools) {
        int head = routing.head(tool);
        if (tool >= 0 && static_cast<size_t>(tool) < task_map.size()) {
            head = task_map[static_cast<size_t>(tool)];
        }
        if (head >= 0 && head < kNumTools) {
            heads.insert(head);
        }
    }
    return heads;
}

void AmsBackendSnapmaker::warn_unloaded_used_heads(const std::string& filename, uint32_t print) {
    auto on_tools = [this, filename, print](std::set<int> tools) {
        if (tools.empty()) {
            spdlog::debug("{} '{}': tools not readable; no used-head check", backend_log_tag(),
                          filename);
            return;
        }
        std::vector<int> unloaded;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (print != print_generation_) {
                return;
            }
            for (int head : heads_for_tools_locked(tools)) {
                const ChannelSnapshot& snap = channel_snapshots_[static_cast<size_t>(head)];
                // The firmware feeds a head the task names before it is used.
                const bool firmware_loads = static_cast<size_t>(head) < extruders_used_.size() &&
                                            extruders_used_[static_cast<size_t>(head)];
                if (!feeder_serves_head(snap) || firmware_loads || feeder_reports_loaded(snap) ||
                    fed_past_feeder_locked(head) ||
                    helix::snapmaker::channel_state_in_progress(snap.state)) {
                    continue;
                }
                unloaded.push_back(head);
            }
        }
        for (int head : unloaded) {
            const std::string tool = helix::ui::tool_label_in_form(
                // HEAD_LABEL_OK: Snapmaker's tools are its heads, so the tool number names the head
                tool_noun(), display_tool_number_style(), helix::ui::tool_label(head), head,
                helix::ui::ToolLabelForm::Full);
            spdlog::warn("{} '{}' uses tool {}, whose feeder reports it not loaded",
                         backend_log_tag(), filename, head);
            publish_notification(
                NoticeSeverity::WARNING,
                fmt::format(fmt::runtime(lv_tr("{} isn't loaded. The print will pause when it "
                                               "needs it.")),
                            tool));
        }
    };
    if (file_tools_probe_) {
        file_tools_probe_(filename, std::move(on_tools));
        return;
    }
    if (!api_ || filename.empty()) {
        return;
    }
    if (!file_facts_) {
        file_facts_ = std::make_unique<FileStartFactsLoader>(api_);
    }
    // The footer at most: the check must not cost a download of the file.
    // The loader is owned here and drops its answer when destroyed.
    file_facts_->load(
        filename,
        [on_tools = std::move(on_tools)](FileStartFacts facts) {
            on_tools(file_tools_used(facts));
        },
        nullptr, nullptr, FileRead::Footer);
}

// Configuration

AmsBackendSnapmaker::HeadEdit
AmsBackendSnapmaker::plan_head_edit_locked(int head, const SlotInfo& before,
                                           const SlotInfo& edited) const {
    HeadEdit plan;
    const auto idx = static_cast<size_t>(head);
    const int held_spool = spoollink_ ? task_spool_id_[idx].value_or(0) : 0;
    const int prior_spool = record_spool_locked(head);
    const int wanted_spool = std::max(edited.spoolman_id, 0);
    const bool relinked = spoollink_ && wanted_spool > 0 && wanted_spool != prior_spool;
    // SpoolLink writes the record of a head it links, so a new link sends
    // none, and a spool it already holds there sends nothing at all.
    if (!relinked) {
        plan.record = plan_record_write_locked(head, edited, before.material != edited.material);
    }
    const bool link = relinked && held_spool != wanted_spool;
    // SpoolLink ties a seated card to the spool it links, which is the
    // user's to decide (edit_follow_up()), so the head is linked past it.
    plan.past_card = link && !link_leaves_card_alone_locked(head, wanted_spool);
    if (plan.past_card) {
        plan.record = plan_link_past_card_locked(head, edited);
    }
    // A lane linked before SpoolLink heard of it. With a card seated this
    // would tie the card to the spool.
    const bool relink_unheard = spoollink_ && !relinked && !plan.record && wanted_spool > 0 &&
                                held_spool == 0 && !tag_has_card_[idx].value_or(true);
    // A link still on its way to SpoolLink is undone like one it holds.
    const bool link_out = spool_edit_out_locked(head) && spool_edit_[idx]->wanted > 0;
    const bool unlink =
        wanted_spool == 0 &&
        (link_out ||
         (held_spool > 0 && (prior_spool > 0 || firmware_spool_head_locked(held_spool) != head)));
    // The firmware may name a spool the lane has not followed yet: only an
    // unlink takes it off the head.
    if (plan.record && !relinked && !unlink && held_spool > 0 && !spool_edit_out_locked(head)) {
        plan.record->spool_id = held_spool;
    }
    // SpoolLink's link leaves the head's flow calibration alone. Every
    // other write here is a SET_PRINT_FILAMENT_CONFIG.
    plan.resets_flow = plan.record || unlink || plan.past_card;
    plan.moves_spool = relinked || unlink;
    plan.writes_record = plan.record || ((link || relink_unheard) && !edited.material.empty());
    plan.spool_changes = plan.record && spoollink_ && plan.record->spool_id != held_spool;
    if (plan.record) {
        // The write sets the spool id itself.
        plan.command =
            build_filament_config_gcode(head, edited, plan.record->force, plan.record->lines,
                                        plan.record->kept_subtype, plan.record->spool_id);
    } else if (plan.past_card || unlink) {
        // SET_SPOOL_ID with 0 would also take a seated card off its spool.
        plan.command = head_spool_gcode(head, wanted_spool);
        plan.spool_changes = true;
    } else if (link || relink_unheard) {
        plan.command = link_spool_gcode(head, wanted_spool);
        plan.spool_changes = true;
    }
    return plan;
}

helix::ams::EditPlan AmsBackendSnapmaker::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                           const SlotInfo& edited) const {
    const HeadEdit head = plan_head_edit_locked(slot_index, before, edited);
    helix::ams::EditPlan plan;
    // Refused, not held back: a held write would leave the lane showing a type the firmware
    // never took.
    if (head.resets_flow && record_writes_held_locked(slot_index)) {
        spdlog::info("{} head {} filament record edit refused while the heads are busy",
                     backend_log_tag(), slot_index);
        plan.refusal = AmsErrorHelper::busy_with_print();
        return plan;
    }
    plan.command = head.command;
    return plan;
}

std::function<void()> AmsBackendSnapmaker::on_edit_started_locked(int slot_index,
                                                                  const SlotInfo& before,
                                                                  const SlotInfo& edited) {
    const auto idx = static_cast<size_t>(slot_index);
    const HeadEdit plan = plan_head_edit_locked(slot_index, before, edited);
    // Left standing, a refused edit's own bookkeeping would write it to the
    // head again as a restore.
    auto put_back = [this, idx, inserted = insert_since_declaration_[idx],
                     card = card_linked_past_[idx], spool = spool_edit_[idx],
                     sent = sent_record_[idx]] {
        std::lock_guard<std::mutex> lock(mutex_);
        insert_since_declaration_[idx] = inserted;
        card_linked_past_[idx] = card;
        spool_edit_[idx] = spool;
        sent_record_[idx] = sent;
    };

    insert_since_declaration_[idx] = false;
    if (plan.moves_spool) {
        card_linked_past_[idx] = plan.past_card ? card_uid_[idx] : std::string{};
    }
    const int wanted_spool = std::max(edited.spoolman_id, 0);
    if (spool_edit_[idx] && spool_edit_[idx]->wanted != wanted_spool) {
        spool_edit_[idx].reset();
    }
    if (plan.spool_changes) {
        spool_edit_[idx] = SpoolEdit{wanted_spool, std::chrono::steady_clock::now() +
                                                       helix::ams::kPendingWriteTimeout};
    }
    if (plan.writes_record) {
        // This write is the record's restore until the firmware echoes it,
        // and a restore before that echo writes this edit again.
        record_restores_made_[idx] = 0;
        note_record_written_locked(idx);
        sent_record_[idx] =
            SentRecord{edited.material, edited.color_rgb & 0xFFFFFFu, edited.translucent,
                       /*unechoed=*/true, task_type_[idx].value_or("")};
    } else if (task_type_[idx].has_value()) {
        // The record already states this edit, or a tag owns it.
        forget_unechoed_edit_locked(idx);
    }
    return put_back;
}

AmsError AmsBackendSnapmaker::can_set_tool_mapping(int /*tool_number*/, int /*slot_index*/) const {
    return AmsErrorHelper::not_supported("Tool mapping not supported on Snapmaker");
}

namespace {

/// What the insert rule judges of one tag reading (#1710): the UID, else the material and color,
/// else "-" for a finished read with no tag. The UID stands bare because records store it so.
std::string fingerprint_from_evidence(const helix::ams::SpoolEvidence& evidence) {
    if (!evidence.tag_uid.empty()) {
        return evidence.tag_uid;
    }
    if (!evidence.material.empty() || evidence.color_rgb.has_value()) {
        return fmt::format("M|{}|{:06X}", evidence.material, evidence.color_rgb.value_or(0u));
    }
    if (evidence.tag_read_complete) {
        return "-";
    }
    return "";
}

/// Inverse of fingerprint_from_evidence(); "" names no reading. A stored color that does not parse
/// reads as none.
std::optional<helix::ams::SpoolEvidence> evidence_from_fingerprint(const std::string& fingerprint) {
    if (fingerprint.empty()) {
        return std::nullopt;
    }
    helix::ams::SpoolEvidence evidence;
    if (fingerprint == "-") {
        evidence.tag_read_complete = true;
        return evidence;
    }
    if (fingerprint.rfind("M|", 0) == 0) {
        // A tag whose UID never decoded: material and color stand, and the
        // UID is the one part of the read still outstanding.
        const size_t split = fingerprint.find('|', 2);
        evidence.material = fingerprint.substr(2, split - 2);
        if (split != std::string::npos) {
            uint32_t color = 0;
            const std::string_view hex(fingerprint.data() + split + 1,
                                       fingerprint.size() - split - 1);
            const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), color, 16);
            if (ec == std::errc{} && ptr == hex.data() + hex.size()) {
                evidence.color_rgb = color;
            }
        }
        return evidence;
    }
    evidence.tag_uid = fingerprint;
    evidence.tag_read_complete = true;
    return evidence;
}

} // namespace

// Status Update Handling

void AmsBackendSnapmaker::apply_extruders_locked(const snapmaker::StatusDelta& delta,
                                                 FrameEffects& fx) {
    for (int i = 0; i < kNumTools; i++) {
        const auto& extruder = delta.extruders[i];
        if (!extruder) {
            continue;
        }

        // The fitted nozzle is on screen, so a new one is a state change.
        auto& tool = extruder_states_[static_cast<size_t>(i)];
        const auto nozzle_before = std::make_pair(tool.nozzle_diameter, tool.nozzle_volume_type);
        tool.apply(*extruder);
        if (std::make_pair(tool.nozzle_diameter, tool.nozzle_volume_type) != nozzle_before) {
            fx.changed = true;
        }

        // A parked tool is not the loaded one. LOADED is written by
        // derive_active_tool_loaded_locked().
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && extruder->park_pin.value_or(false) && slot->status != SlotStatus::AVAILABLE) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        }
    }
}

bool AmsBackendSnapmaker::tool_change_running() const {
    if (AmsBackend::tool_change_running()) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return tool_change_in_flight_locked();
}

bool AmsBackendSnapmaker::tool_change_in_flight_locked() const {
    const bool pending = pending_tool_ >= 0 && std::chrono::steady_clock::now() < pending_until_;
    return pending || system_info_.action == AmsAction::SELECTING ||
           std::any_of(extruder_states_.begin(), extruder_states_.end(),
                       [](const auto& e) { return e.activating_move; });
}

void AmsBackendSnapmaker::apply_active_tool_locked(const snapmaker::StatusDelta& delta,
                                                   FrameEffects& fx) {
    // Only a frame that says something about the heads moves the active tool.
    bool has_extruder_data = false;
    int active = -1;
    for (int i = 0; i < kNumTools; i++) {
        if (extruder_states_[i].active_pin ||
            (!extruder_states_[i].state.empty() && extruder_states_[i].state != "PARKED")) {
            active = i;
            has_extruder_data = true;
            break;
        }
    }
    if (delta.toolhead_extruder) {
        // toolhead.extruder names the last head used, not a mounted one, so a head reporting
        // PARKED stays off the carriage (#1784).
        if (const auto tool_number = helix::tool_number_for_extruder(*delta.toolhead_extruder)) {
            const bool named_head_parked = *tool_number >= 0 && *tool_number < kNumTools &&
                                           extruder_states_[*tool_number].state == "PARKED";
            if (!named_head_parked) {
                active = *tool_number;
            }
        }
        has_extruder_data = true;
    } else {
        // A park changes only the head's own fields: its state, and its active pin, which can drop
        // a frame later with no state beside it.
        const bool frame_has_head_data = std::any_of(delta.extruders.begin(), delta.extruders.end(),
                                                     [](const auto& e) { return e.has_value(); });
        const int current = system_info_.current_tool;
        if (frame_has_head_data && current >= 0 && current < kNumTools &&
            extruder_states_[current].state == "PARKED" && !extruder_states_[current].active_pin) {
            has_extruder_data = true;
        }
    }
    if (active >= 0 && active == pending_tool_) {
        pending_tool_ = -1; // the requested head arrived
    }
    if (active < 0 && has_extruder_data && tool_change_in_flight_locked()) {
        // The old head docks before the new one reports, so every head reads
        // PARKED for a frame mid-change. That is not an empty carriage.
        has_extruder_data = false;
    }
    if (has_extruder_data && active != system_info_.current_tool) {
        if (system_info_.current_tool >= 0 && system_info_.current_tool < kNumTools) {
            auto* prev_slot = system_info_.units[0].get_slot(system_info_.current_tool);
            if (prev_slot && prev_slot->status == SlotStatus::LOADED) {
                prev_slot->status = SlotStatus::AVAILABLE;
            }
        }
        system_info_.current_tool = active;
        system_info_.current_slot = active; // 1:1 tool-to-slot on Snapmaker
        fx.changed = true;
    }
}

void AmsBackendSnapmaker::apply_filament_detect_locked(const snapmaker::StatusDelta& delta,
                                                       FrameEffects& fx) {
    if (!delta.filament_detect) {
        return;
    }
    const auto& detect = *delta.filament_detect;

    for (int i = 0; i < kNumTools; i++) {
        if (detect.info[i]) {
            apply_rfid_entry_locked(i, *detect.info[i], fx);
        }
    }

    // The tag reader's own presence reads 0 once filament is fed through it, so it only seeds a
    // status nothing better has spoken for.
    for (int i = 0; i < kNumTools; i++) {
        if (!detect.state[i]) {
            continue;
        }
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot) {
            if (slot->status == SlotStatus::UNKNOWN) {
                slot->status = (*detect.state[i] != 0) ? SlotStatus::AVAILABLE : SlotStatus::EMPTY;
            }
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_rfid_entry_locked(int i, const SnapmakerRfidInfo& rfid,
                                                  FrameEffects& fx) {
    // What the insert rule judges, taken before any early exit. A decoded MAIN_TYPE with no UID
    // leaves the read unfinished. NONE with no UID is a reader that is off, a spool with no tag or
    // an empty channel, so it is no evidence.
    tag_names_identity_[static_cast<size_t>(i)] =
        rfid.main_type != "NONE" || (!rfid.sub_type.empty() && rfid.sub_type != "NONE");
    tag_has_card_[static_cast<size_t>(i)] = rfid.has_card;
    if (rfid.has_card.value_or(false)) {
        card_seen_[static_cast<size_t>(i)] = true;
    }
    const std::string card = rfid.has_card.value_or(false) ? rfid.uid : std::string{};
    if (card != card_uid_[static_cast<size_t>(i)]) {
        card_uid_[static_cast<size_t>(i)] = card;
        card_spool_[static_cast<size_t>(i)] = 0;
    }
    helix::ams::SpoolEvidence& evidence = fx.observed_evidence[i];
    evidence.tag_uid = rfid.uid;
    if (!rfid.uid.empty()) {
        evidence.tag_read_complete = true;
    }
    // This entry is the reader's answer for the spool that just went in: a UID or MAIN_TYPE
    // verifies it, anything else means no tag stands behind it (#1710).
    if (pending_insert_passes_[i] > 0) {
        pending_insert_passes_[i] = 0;
        if (rfid.uid.empty() && rfid.main_type == "NONE") {
            insert_verdict_[i] = InsertIdentity::NoTag;
            fx.unverified_insert_lanes.push_back(i);
        } else {
            insert_verdict_[i] = InsertIdentity::FromTag;
        }
    }
    if (rfid.main_type != "NONE") {
        evidence.material = rfid.main_type;
        if (helix::ams::is_declarable_color(rfid.color_rgb)) {
            evidence.color_rgb = rfid.color_rgb;
        }
    }

    // An entry naming no tag ends what an earlier tag stated.
    if (rfid.main_type == "NONE") {
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && !*tag_names_identity_[static_cast<size_t>(i)] &&
            retract_tag_reading_locked(i, *slot)) {
            fx.changed = true;
        }
        return;
    }
    // A filled entry with no card was written over the API (the Extended Firmware's
    // filament_detect/set), not read off a spool. An unreadable CARD_UID says nothing either way.
    if (rfid.has_card == std::optional<bool>(false)) {
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && retract_tag_reading_locked(i, *slot)) {
            fx.changed = true;
        }
        return;
    }

    auto* slot = system_info_.units[0].get_slot(i);
    if (slot) {
        slot->material = rfid.main_type;
        auto brand = !rfid.manufacturer.empty() ? rfid.manufacturer : rfid.vendor;
        if (brand != "NONE")
            slot->brand = brand;
        slot->color_rgb = rfid.color_rgb;
        slot->total_weight_g = static_cast<float>(rfid.weight_g);
        // What the vendor printed: it survives the spool leaving, so it carries no presence. Every
        // value is this entry's own, never slot->*, which may hold a user's edit.
        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        if (!rfid.main_type.empty())
            cache.material = rfid.main_type;
        // An absent vendor and "NONE" both say the tag names none.
        if (!brand.empty() && brand != "NONE")
            cache.brand = brand;
        // The default slot color stands for "no reading".
        if (helix::ams::is_declarable_color(rfid.color_rgb))
            cache.color_rgb = rfid.color_rgb;
        // SUB_TYPE is the product line inside MAIN_TYPE ("Silk" inside "PLA").
        if (!rfid.sub_type.empty() && rfid.sub_type != "NONE")
            cache.product_name = rfid.sub_type;
        if (rfid.weight_g > 0)
            cache.total_weight_g = static_cast<float>(rfid.weight_g);
        record_tag_reading_locked(i, rfid, cache, *slot);
        // Blank when the tag names no line: a kept name would outlive its spool.
        slot->spool_name = tag_spool_name(cache);
        tag_firmware_[static_cast<size_t>(i)] = cache;
        file_head_firmware_locked(i);
    }
    fx.changed = true;
}

void AmsBackendSnapmaker::apply_feed_channels_locked(const snapmaker::StatusDelta& delta,
                                                     FrameEffects& fx) {
    for (const auto& channel : delta.feed_channels) {
        apply_feed_channel_locked(channel, fx);
    }
}

void AmsBackendSnapmaker::apply_feed_channel_locked(const snapmaker::FeedChannelDelta& channel,
                                                    FrameEffects& fx) {
    const int i = channel.lane;
    if (channel.filament_detected) {
        apply_port_presence_locked(i, *channel.filament_detected, fx);
    }

    // "" and "ok" are the values for "nothing to report".
    const std::string state = channel.channel_state.value_or("");
    const std::string error = channel.channel_error.value_or("ok");

    // Frames are deltas: only the keys this one carries overwrite the snapshot.
    ChannelSnapshot snap = channel_snapshots_[static_cast<size_t>(i)];
    const bool was_load_confirmed = feeder_reports_loaded(snap);
    const std::string prev_state = snap.state;
    const std::string prev_action_state = snap.action_state;
    if (channel.channel_state) {
        snap.state = *channel.channel_state;
    }
    if (channel.channel_action_state) {
        snap.action_state = *channel.channel_action_state;
    }
    if (channel.channel_error) {
        snap.error = *channel.channel_error;
    }
    if (channel.filament_detected) {
        snap.filament_detected = *channel.filament_detected;
    }
    if (channel.filament_at_extruder) {
        snap.at_extruder = *channel.filament_at_extruder;
    }
    if (channel.module_exist) {
        snap.module_exist = *channel.module_exist;
        snap.module_reported = true;
    }
    if (channel.disable_auto) {
        // The Auto loading row shows this, so a change redraws the overlay.
        if (!snap.auto_reported || snap.disable_auto != *channel.disable_auto) {
            fx.changed = true;
        }
        snap.disable_auto = *channel.disable_auto;
        snap.auto_reported = true;
    }
    // The job and the batch read the operation's outcome; the latch and the step bar read where
    // the filament is. They differ only when the outcome survives in channel_action_state alone.
    helix::snapmaker::OpOutcome resolved = helix::snapmaker::resolve_op_outcome(
        snap.state, prev_action_state, snap.action_state, snap.pending_outcome);
    snap.pending_outcome = std::move(resolved.held);
    const std::optional<std::string> settled_outcome = std::move(resolved.outcome);
    if (feeder_reports_loaded(snap) && !was_load_confirmed && load_unconfirmed_[i]) {
        spdlog::info("{} tool {} reports '{}' with no error; Resume may proceed", backend_log_tag(),
                     i, snap.state);
        load_unconfirmed_[i] = false;
    }
    channel_snapshots_[static_cast<size_t>(i)] = std::move(snap);
    // A terminal ends the op or marks the lane only when this
    // frame moved the channel to it; see observed_change.
    const bool outcome_is_new =
        settled_outcome.has_value() || helix::snapmaker::observed_change(prev_state, state);

    const ChannelStateInfo info = classify_channel_state(state);
    std::string op_state = settled_outcome ? *settled_outcome : state;
    ChannelStateInfo op_info = settled_outcome ? classify_channel_state(op_state) : info;
    if (!settled_outcome && state == "preload_finish") {
        if (preload_in_flight_[i]) {
            op_info.is_terminal = true;
        } else if (unload_in_flight_[i] && preload_finish_ends_unload_locked(i)) {
            // The unload's outcome, for the op lifecycle, the unloaded-lane
            // grace and the batch cursor alike.
            op_state = "unload_finish";
            op_info = classify_channel_state(op_state);
        }
    }
    if (helix::snapmaker::channel_state_in_progress(state)) {
        preload_in_flight_[i] = state.rfind("preload_", 0) == 0;
        unload_in_flight_[i] = state.rfind("unload_", 0) == 0;
    } else if (!state.empty()) {
        preload_in_flight_[i] = false;
        unload_in_flight_[i] = false;
    }

    // The first frame of a subscription is whole, which rebuilds the marks after a reconnect.
    if ((channel.channel_state || channel.channel_error) &&
        feed_failure_reported(channel_snapshots_[static_cast<size_t>(i)])) {
        mark_load_unconfirmed_locked(i, op_state);
    }
    // Decisive is loaded with no error, or a failure. load_finish can land a frame before
    // channel_error turns ok.
    if (refeed_wait_ && refeed_wait_->slot == i &&
        (channel.channel_state || channel.channel_error)) {
        const ChannelSnapshot& now = channel_snapshots_[static_cast<size_t>(i)];
        if (feeder_reports_loaded(now) || feed_failure_reported(now)) {
            fx.refeed_settled = true;
        }
    }

    apply_channel_progress_locked(i, state, info, fx);
    apply_channel_outcome_locked(i, op_state, op_info, error, outcome_is_new, fx);
    advance_batch_locked(i, op_state, op_info, fx);

    if (!state.empty() || settled_outcome) {
        spdlog::debug("[AmsBackendSnapmaker] tool {} channel_state='{}' "
                      "op_state='{}' error='{}' -> action={} current_slot={}",
                      i, state, op_state, error, ams_action_to_string(fx.action),
                      system_info_.current_slot);
    }
}

void AmsBackendSnapmaker::apply_port_presence_locked(int i, bool detected, FrameEffects& fx) {
    if (i >= 0 && i < kNumTools) {
        // A rise is an insert, except the first sighting and a feed the firmware drives itself,
        // which drops and raises this flag too. The tag reader answers a frame or two later
        // (#1710). This runs before the frame's channel_state, which cancels what the order
        // missed.
        const bool firmware_driven = batch_.active || helix::snapmaker::channel_state_in_progress(
                                                          channel_snapshots_[i].state);
        if (detected && feed_presence_seen_[i] && !port_sensor_filament_present_[i] &&
            !firmware_driven && !head_is_upstream_fed_locked(i)) {
            pending_insert_passes_[i] = 1;
            insert_verdict_[i] = InsertIdentity::NotRead;
            insert_since_declaration_[i] = true;
            forget_unechoed_edit_locked(i);
        } else if (!detected) {
            pending_insert_passes_[i] = 0;
        }
        port_sensor_filament_present_[i] = detected;
        if (!detected) {
            port_emptied_since_load_[i] = true;
        }
        feed_presence_seen_[i] = true;
    }
    auto* slot = system_info_.units[0].get_slot(i);
    if (slot) {
        if (detected &&
            (slot->status == SlotStatus::EMPTY || slot->status == SlotStatus::UNKNOWN)) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        } else if (!detected && slot->status != SlotStatus::LOADED) {
            slot->status = SlotStatus::EMPTY;
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_channel_progress_locked(int i, const std::string& state,
                                                        const ChannelStateInfo& info,
                                                        FrameEffects& fx) {
    // The firmware moved the filament itself: no spool went in.
    if (pending_insert_passes_[i] > 0 &&
        (info.action == AmsAction::LOADING || info.action == AmsAction::UNLOADING)) {
        pending_insert_passes_[i] = 0;
    }

    if (!state.empty()) {
        feed_presence_seen_[i] = true;
    }

    // -1 for a resting or finished state. Kept when the frame reports no state.
    if (!state.empty()) {
        if (system_info_.operation_phase != info.phase) {
            system_info_.operation_phase = info.phase;
            fx.changed = true;
        }
    }

    if (fx.in_progress_head < 0 &&
        (info.action == AmsAction::LOADING || info.action == AmsAction::UNLOADING)) {
        fx.in_progress_head = i;
    }

    if (!state.empty() && !info.ignore) {
        if (info.sets_loaded) {
            port_emptied_since_load_[i] = false;
        }
        if (info.sets_loaded && !loaded_at_toolhead_[i]) {
            loaded_at_toolhead_[i] = true;
            fx.changed = true;
        } else if (info.clears_loaded && loaded_at_toolhead_[i]) {
            loaded_at_toolhead_[i] = false;
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_channel_outcome_locked(int i, const std::string& op_state,
                                                       const ChannelStateInfo& op_info,
                                                       const std::string& error,
                                                       bool outcome_is_new, FrameEffects& fx) {
    // An idle empty lane reads "no_filament", and briefly *_fail when the firmware tries to feed a
    // lane left empty for a multi-color print. Neither may put the backend into ERROR.
    const bool has_error_token = error != "ok" && !error.empty() && error != "none";
    if (has_error_token || op_info.is_fail) {
        if (!lane_counts_for_fault_locked(i, op_info.action)) {
            spdlog::debug("[AmsBackendSnapmaker] ignoring error (token='{}' state='{}') "
                          "on idle empty lane {} (not operating, not active)",
                          error, op_state, i);
        } else {
            fx.action = AmsAction::ERROR;
            if (!job_.running()) {
                job_.clear_failure(); // the channel names the feeder and what to do
            }
            if (op_info.is_fail && outcome_is_new) {
                cool_head_later(i);
            }
            system_info_.operation_detail = channel_fault_detail(has_error_token, error, op_state,
                                                                 helix::lane_noun_for(*this, i), i);
            channel_fault_text_ = ChannelFaultText{i, has_error_token, error, op_state,
                                                   system_info_.operation_detail};
            fx.changed = true;
        }
    } else if (!op_state.empty() && !op_info.ignore) {
        // No error — drive the action / operation lifecycle from
        // the classifier.
        if (op_info.action == AmsAction::LOADING || op_info.action == AmsAction::UNLOADING) {
            fx.changed = fx.changed || fx.action != op_info.action;
            fx.action = op_info.action;
        } else if (op_info.is_terminal) {
            // current_slot stays: it is the head on the carriage. A head fed by hand reads
            // unload_finish for good, and an unload with no slot sends the bare
            // INNER_FILAMENT_UNLOAD, which runs on T0.
            if (op_state == "unload_finish" && outcome_is_new) {
                fx.unloaded_lanes.push_back(i);
            }
            if (outcome_is_new && ams_action_is_busy(fx.action)) {
                fx.action = AmsAction::IDLE;
                system_info_.operation_detail.clear();
                cool_head_later(i);
                fx.changed = true;
            }
        }
        // A resting state leaves the action alone: one also appears while the nozzle heats for an
        // unload.
    }
}

bool AmsBackendSnapmaker::lane_counts_for_fault_locked(int i, AmsAction op_action) const {
    const auto* slot = system_info_.units.empty() ? nullptr : system_info_.units[0].get_slot(i);
    const bool lane_empty = slot == nullptr || !slot->is_present();
    const bool active_lane = system_info_.current_slot == i || system_info_.current_tool == i;
    const bool op_in_progress =
        op_action == AmsAction::LOADING || op_action == AmsAction::UNLOADING;
    return !lane_empty || op_in_progress || active_lane;
}

std::optional<std::string>
AmsBackendSnapmaker::live_fault_text(const std::set<int>& tools_used) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < kNumTools; ++i) {
        const ChannelSnapshot& snap = channel_snapshots_[i];
        // A failed state can stay until the next load or unload, so a head the
        // print does not use, or one no automatic feeder serves, says nothing.
        if ((!tools_used.empty() && !tools_used.count(i)) || !feeder_serves_head(snap) ||
            loads_by_hand_locked(i) || head_is_upstream_fed_locked(i) ||
            !feed_failure_reported(snap) ||
            !lane_counts_for_fault_locked(i, classify_channel_state(snap.state).action)) {
            continue;
        }
        return channel_fault_detail(channel_error_is_fault(snap.error), snap.error, snap.state,
                                    helix::lane_noun_for(*this, i), i);
    }
    return std::nullopt;
}

void AmsBackendSnapmaker::advance_batch_locked(int i, const std::string& op_state,
                                               const ChannelStateInfo& op_info, FrameEffects& fx) {
    // Only the cursor head advances the batch, and only at the direction's own end:
    // manual_sta_finish is no load_finish. Runs after the outcome above, whose
    // operation_detail.clear() would wipe the progress line.
    if (batch_.active && i == batch_.heads[batch_.cursor]) {
        if (op_info.is_fail) {
            batch_.active = false;
            fx.batch_failed_head = i;
            fx.batch_failed_state = op_state;
        } else if (op_state == (batch_.load ? "load_finish" : "unload_finish")) {
            ++batch_.cursor;
            batch_.active = batch_.cursor < batch_.heads.size();
            if (batch_.active) {
                system_info_.operation_detail = batch_progress_text(batch_);
            } else {
                // No later frame clears the line once the action is IDLE.
                system_info_.operation_detail.clear();
            }
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_batch_state_locked(const snapmaker::StatusDelta& delta,
                                                   FrameEffects& fx) {
    // The firmware's own word that the script ended, however it ended.
    if (delta.batch_doing && !*delta.batch_doing && batch_.active) {
        batch_.active = false;
        fx.batch_retired = true;
        fx.changed = true;
        spdlog::info("{} batch macro reports doing=false — retiring the active plan",
                     backend_log_tag());
    }
}

void AmsBackendSnapmaker::apply_working_slot_locked(FrameEffects& fx) {
    // The batch cursor, else the head whose channel is at work, else none. A frame with no channel
    // in it keeps the last answer. current_slot stays the carriage's.
    int working_slot = -1;
    if (batch_.active) {
        working_slot = batch_.heads[batch_.cursor];
    } else if (ams_action_is_busy(fx.action)) {
        if (fx.in_progress_head >= 0) {
            working_slot = fx.in_progress_head;
        } else if (!fx.batch_retired) {
            working_slot = system_info_.operation_working_slot;
        }
    }
    if (system_info_.operation_working_slot != working_slot) {
        system_info_.operation_working_slot = working_slot;
        fx.changed = true;
    }
}

void AmsBackendSnapmaker::apply_print_task_config_locked(const snapmaker::StatusDelta& delta,
                                                         FrameEffects& fx) {
    if (!delta.print_task_config) {
        return;
    }
    const auto& ptc = *delta.print_task_config;

    const auto replenish_before = print_preferences_.auto_replenish;
    print_preferences_.merge(ptc.preferences);
    // Auto-replenish is the Endless Spool switch, which AmsState republishes
    // only on a change event.
    if (print_preferences_.auto_replenish != replenish_before) {
        fx.changed = true;
    }

    apply_task_routing_locked(ptc, fx);
    apply_task_slot_identity_locked(ptc, fx);
    apply_task_spool_ids_locked(ptc, fx);
}

void AmsBackendSnapmaker::apply_task_routing_locked(const snapmaker::PrintTaskConfigDelta& ptc,
                                                    FrameEffects& fx) {
    if (ptc.extruder_map_table && *ptc.extruder_map_table != extruder_map_table_) {
        spdlog::debug("[AMS Snapmaker] extruder_map_table changed ({} entries)",
                      ptc.extruder_map_table->size());
        extruder_map_table_ = *ptc.extruder_map_table;
        fx.changed = true;
    }

    // extruders_used: [bool x4], the heads this task uses. Gates whether the map
    // above may be read at all (see the member's doc comment).
    if (ptc.extruders_used && *ptc.extruders_used != extruders_used_) {
        extruders_used_ = *ptc.extruders_used;
        fx.changed = true;
    }

    // Kept for a reprint: once the print ends the firmware resets both fields. Judged on the held
    // state, since a frame may carry only one of them. An empty table is not an answer.
    const bool task_configured_now =
        std::any_of(extruders_used_.begin(), extruders_used_.end(), [](bool b) { return b; });
    if (task_configured_now && !extruder_map_table_.empty() &&
        last_task_extruder_map_ != extruder_map_table_) {
        last_task_extruder_map_ = extruder_map_table_;
        spdlog::debug("[AMS Snapmaker] recorded task routing ({} entries) for reprint",
                      last_task_extruder_map_.size());
    }
}

void AmsBackendSnapmaker::apply_task_slot_identity_locked(
    const snapmaker::PrintTaskConfigDelta& ptc, FrameEffects& fx) {
    // filament_exist: whether filament is loaded per slot
    for (int i = 0; i < kNumTools; i++) {
        if (!ptc.filament_exist[i]) {
            continue;
        }
        const bool exists = *ptc.filament_exist[i];
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot) {
            if (exists && slot->status != SlotStatus::LOADED) {
                slot->status = SlotStatus::AVAILABLE;
            } else if (!exists) {
                slot->status = SlotStatus::EMPTY;
            }
            fx.changed = true;
        }
    }

    // Whoever set the record, it is what the head prints with, so it is the lane's Firmware
    // reading (file_head_firmware_locked()).
    for (int i = 0; i < kNumTools; i++) {
        auto* slot = system_info_.units[0].get_slot(i);
        if (!slot) {
            continue;
        }
        if (ptc.filament_type[i]) {
            task_type_[static_cast<size_t>(i)] = *ptc.filament_type[i];
            // Base type only (e.g., "PLA") for compact display; firmware's
            // spelling of no type is no material.
            slot->material = task_field_value(ptc.filament_type[i]);
            // Flow calibration and RESUME both stop on a head whose record
            // names no type (`not edit filament info`).
            slot->material_required = is_unset_task_field(*ptc.filament_type[i]);
            fx.changed = true;
        }
        if (ptc.filament_vendor[i]) {
            task_vendor_[static_cast<size_t>(i)] = *ptc.filament_vendor[i];
            slot->brand = task_field_value(ptc.filament_vendor[i]);
            fx.changed = true;
        }
        if (ptc.filament_sub_type[i]) {
            task_subtype_[static_cast<size_t>(i)] = *ptc.filament_sub_type[i];
        }
        if (ptc.filament_color_multi[i]) {
            task_color_multi_[static_cast<size_t>(i)] = *ptc.filament_color_multi[i];
        }
        if (ptc.filament_official[i]) {
            task_official_[static_cast<size_t>(i)] = *ptc.filament_official[i];
        }
        if (ptc.filament_color_rgba[i]) {
            if (const auto color = snapmaker::color_from_rgba_hex(*ptc.filament_color_rgba[i])) {
                task_color_[static_cast<size_t>(i)] = color->rgb;
                task_translucent_[static_cast<size_t>(i)] = color->translucent;
                slot->color_rgb = color->rgb;
                slot->translucent = color->translucent;
            }
            fx.changed = true;
        }
        if (ptc.filament_type[i] || ptc.filament_color_rgba[i]) {
            settle_unechoed_edit_locked(static_cast<size_t>(i));
        }
    }
}

void AmsBackendSnapmaker::apply_toolhead_sensors_locked(const snapmaker::StatusDelta& delta,
                                                        FrameEffects& fx) {
    // A motion runout during a print, a copy of the toolhead switch otherwise.
    for (const auto& sensor : delta.toolhead_sensors) {
        const int tool_idx = sensor.tool;

        // `enabled` rides the same status objects and gates loading: a sensor
        // the firmware has disabled cannot confirm feed.
        if (sensor.enabled) {
            channel_snapshots_[static_cast<size_t>(tool_idx)].sensor_enabled = *sensor.enabled;
            channel_snapshots_[static_cast<size_t>(tool_idx)].sensor_off = !*sensor.enabled;
        }
        if (!sensor.filament_detected) {
            continue;
        }
        const bool present = *sensor.filament_detected;
        if (!toolhead_switch_reported_[tool_idx]) {
            toolhead_switch_reported_[tool_idx] = true;
            fx.changed = true;
            // The unit has a toolhead sensor once any head reports its switch.
            system_info_.units[0].has_toolhead_sensor = true;
        }
        if (sensor_filament_present_[tool_idx] != present) {
            sensor_filament_present_[tool_idx] = present;
            fx.changed = true;
            spdlog::info("{} Tool {} filament sensor: {} ({})", backend_log_tag(), tool_idx,
                         present ? "PRESENT" : "RUNOUT", sensor.object);
        }
    }
}

void AmsBackendSnapmaker::derive_active_tool_loaded_locked(FrameEffects& fx) {
    // Derived from held state, since a pick and its channel_state often arrive in different
    // frames. filament_loaded follows a reported toolhead switch, else the latch; LOADED needs the
    // latch and no runout.
    if (system_info_.current_tool >= 0 && system_info_.current_tool < kNumTools) {
        const int t = system_info_.current_tool;
        const bool switch_known = toolhead_switch_reported_[t];
        const bool in_toolhead = switch_known ? sensor_filament_present_[t] : head_loaded_locked(t);
        if (system_info_.filament_loaded != in_toolhead) {
            system_info_.filament_loaded = in_toolhead;
            fx.changed = true;
        }
        const bool at_nozzle =
            head_loaded_locked(t) && (!switch_known || sensor_filament_present_[t]);
        auto* slot = system_info_.units[0].get_slot(t);
        if (slot && at_nozzle && slot->status == SlotStatus::AVAILABLE) {
            slot->status = SlotStatus::LOADED;
            fx.changed = true;
        } else if (slot && !at_nozzle && slot->status == SlotStatus::LOADED) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        }
    } else if (system_info_.filament_loaded) {
        system_info_.filament_loaded = false;
        fx.changed = true;
    }
}

void AmsBackendSnapmaker::demote_runout_slots_locked(FrameEffects& fx) {
    // AVAILABLE, not LOADED or EMPTY: the spool is still there, and Load has to be on offer.
    for (int i = 0; i < kNumTools; ++i) {
        if (sensor_filament_present_[i])
            continue;
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && slot->status == SlotStatus::LOADED) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::converge_lanes_locked(FrameEffects& fx) {
    if (spoollink_) {
        release_moved_spools_locked(fx);
    }
    // Once per frame, after every section has written its fields. The insert rule runs first, on
    // what the firmware said, then the lane is painted.
    for (int i = 0; i < kNumTools; ++i) {
        auto* slot = system_info_.units[0].get_slot(i);
        if (!slot)
            continue;

        // A read that never lands must not hold the verdict forever (#1710).
        if (pending_insert_passes_[i] > 0 &&
            ++pending_insert_passes_[i] > kSnapPendingInsertPasses) {
            pending_insert_passes_[i] = 0;
            insert_verdict_[i] = InsertIdentity::NoTag;
            fx.unverified_insert_lanes.push_back(i);
        }

        check_hardware_event_clear(*slot, i, fx.observed_evidence[i]);
        // For OrcaSlicer and other readers of the lane record. Only the firmware's own fields: the
        // painted slot may carry an edit still on its way. A record the firmware reset states
        // nothing, or the copy would erase what record_restores_locked() writes back.
        file_head_firmware_locked(i);
        const auto ti = static_cast<size_t>(i);
        const bool holds_filament =
            slot->status == SlotStatus::AVAILABLE || slot->status == SlotStatus::LOADED;
        const bool record_reset = task_type_[ti] && is_unset_task_field(*task_type_[ti]);
        if (holds_filament && !record_reset) {
            if (task_type_[ti] && task_color_[ti]) {
                mirror_firmware_identity_locked(i, *task_color_[ti], *task_type_[ti],
                                                task_translucent_[ti]);
            } else if (const auto& tag = tag_firmware_[ti];
                       tag && tag->color_rgb && tag->material) {
                mirror_firmware_identity_locked(i, *tag->color_rgb, *tag->material);
            }
        }

        // The port sensor sees the spool side, the latch filament fed through to the nozzle. A
        // lane filament_feed never reported stays silent.
        if (feed_presence_seen_[i]) {
            helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
            sensed.present = port_sensor_filament_present_[i] || head_loaded_locked(i);
            helix::ams::ingest(lane_id(i), sensed);
        }

        paint_lane_locked(i, *slot);
    }
}

void AmsBackendSnapmaker::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto found = tag_readings_.find(slot_index);
    const helix::ams::TagReading tag =
        found == tag_readings_.end() ? helix::ams::TagReading{} : found->second;
    slot.nozzle_temp_min = tag.nozzle_temp_min.value_or(0);
    slot.nozzle_temp_max = tag.nozzle_temp_max.value_or(0);
    slot.bed_temp = tag.bed_temp.value_or(0);
}

void AmsBackendSnapmaker::record_tag_reading_locked(int slot_index, const SnapmakerRfidInfo& rfid,
                                                    const helix::ams::Observation& cache,
                                                    SlotInfo& slot) {
    helix::ams::TagReading& kept = tag_readings_[slot_index];
    const std::string previous_multi = kept.multi_color_hexes;
    {
        helix::ams::TagReading reading = helix::ams::tag_reading_from(cache);
        // Zero is the firmware's spelling of a temperature the tag left out.
        if (rfid.hotend_min_temp > 0) {
            reading.nozzle_temp_min = rfid.hotend_min_temp;
        }
        if (rfid.hotend_max_temp > 0) {
            reading.nozzle_temp_max = rfid.hotend_max_temp;
        }
        if (rfid.bed_temp > 0) {
            reading.bed_temp = rfid.bed_temp;
        }
        reading.multi_color_hexes = rfid.multi_color_hexes;
        kept = std::move(reading);
    }

    // The record names no color list, so the tag's is laid on here, except while an edit's color
    // is on its way to the head.
    if (const auto pending = helix::ams::lane_sources(lane_id(slot_index)).pending;
        pending.has_value() && pending->color_rgb.has_value()) {
        return;
    }
    const std::string& now = kept.multi_color_hexes;
    if (!now.empty()) {
        slot.multi_color_hexes = now;
    } else if (!previous_multi.empty() && slot.multi_color_hexes == previous_multi) {
        slot.multi_color_hexes.clear();
        slot.color_mode.clear();
    }
}

bool AmsBackendSnapmaker::tag_owns_filament_record(int slot_index) const {
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // plan_record_write_locked() sends nothing for such a head.
    return !record_write_needs_force_locked(slot_index).has_value();
}

void AmsBackendSnapmaker::file_head_firmware_locked(int head) {
    const auto idx = static_cast<size_t>(head);
    helix::ams::Observation stated = tag_firmware_[idx].value_or(
        helix::ams::Observation(helix::ams::ObservationSource::Firmware));
    bool says_anything = tag_firmware_[idx].has_value();
    // The record's type and color outrank the tag's. Its vendor is only Snapmaker or Generic, not
    // the spool's brand, which stays the tag's or the lane record's.
    if (task_type_[idx] && !is_unset_task_field(*task_type_[idx])) {
        stated.material = *task_type_[idx];
        if (task_color_[idx]) {
            stated.color_rgb = *task_color_[idx];
            stated.translucent = task_translucent_[idx];
        }
        says_anything = true;
    }
    const helix::ams::LaneId lane = lane_id(head);
    if (says_anything) {
        helix::ams::ingest(lane, stated);
    } else if (helix::ams::lane_sources(lane).firmware.has_value()) {
        helix::ams::drop_lane_source(lane, helix::ams::ObservationSource::Firmware);
    }
}

bool AmsBackendSnapmaker::retract_tag_reading_locked(int slot_index, SlotInfo& slot) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    const std::optional<helix::ams::Observation> cache =
        std::exchange(tag_firmware_[static_cast<size_t>(slot_index)], std::nullopt);
    if (!cache.has_value()) {
        return false;
    }
    file_head_firmware_locked(slot_index);

    // A field still holding the dropped value got it from the tag: the head's record takes it
    // back, or it goes blank. A field that moved since is someone else's.
    const auto i = static_cast<size_t>(slot_index);
    if (cache->material.has_value() && slot.material == *cache->material) {
        slot.material = task_field_value(task_type_[i]);
    }
    if (cache->brand.has_value() && slot.brand == *cache->brand) {
        slot.brand = task_field_value(task_vendor_[i]);
    }
    if (cache->color_rgb.has_value() && slot.color_rgb == *cache->color_rgb) {
        slot.color_rgb = task_color_[i].value_or(kAmsDefaultSlotColor);
    }
    // A user's own weight is told apart only by the lane holding an edit or a bound spool.
    const helix::ams::LaneSources sources = helix::ams::lane_sources(lane);
    const bool user_declared = sources.pending.has_value() || sources.spoolman.has_value();
    if (!user_declared && slot.total_weight_g == cache->total_weight_g) {
        slot.total_weight_g = SlotInfo{}.total_weight_g;
    }
    if (const auto kept = tag_readings_.find(slot_index);
        kept != tag_readings_.end() && !kept->second.multi_color_hexes.empty() &&
        slot.multi_color_hexes == kept->second.multi_color_hexes) {
        slot.multi_color_hexes.clear();
        slot.color_mode.clear();
    }
    tag_readings_.erase(slot_index);
    if (cache->product_name.has_value()) {
        if (slot.spool_name == *cache->product_name) {
            slot.spool_name.clear();
        }
        if (slot.product_name == *cache->product_name) {
            slot.product_name.clear();
        }
    }
    spdlog::debug("{} Slot {} tag reader names no tag, dropped the cached tag reading",
                  backend_log_tag(), slot_index);
    return true;
}

void AmsBackendSnapmaker::track_active_port_present_locked(FrameEffects& fx) {
    // The runout dialog gates Resume on the port, which sees a spool the moment it goes back in,
    // not on the toolhead sensor, which reads runout until extrusion (#991). No active tool, or
    // one loaded by hand, reads as present.
    int active_tool = system_info_.current_tool;
    bool active_port_present = !(active_tool >= 0 && active_tool < kNumTools) ||
                               port_sensor_filament_present_[active_tool] ||
                               loads_by_hand_locked(active_tool);
    int port_val = active_port_present ? 1 : 0;
    if (port_val != last_published_port_present_) {
        last_published_port_present_ = port_val;
        fx.port_present_changed = true;
    }
}

void AmsBackendSnapmaker::converge_locked(FrameEffects& fx) {
    derive_active_tool_loaded_locked(fx);
    demote_runout_slots_locked(fx);
    converge_lanes_locked(fx);
    converge_hand_fed_slots_locked(fx);
    track_active_port_present_locked(fx);
}

void AmsBackendSnapmaker::handle_status(const nlohmann::json& status) {
    FrameEffects fx;
    std::string batch_macro_object;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        batch_macro_object = batch_macro_object_;
    }
    const snapmaker::StatusDelta delta = snapmaker::parse_status(status, batch_macro_object);

    { // Scope lock — emit_event MUST be called outside mutex_ to avoid deadlock
      // with sync_from_backend() which acquires mutex_ via get_system_info()
        std::lock_guard<std::mutex> lock(mutex_);
        fx.action = job_.reported();

        update_feed_channels_locked(status);

        bool frame_names_state = false;
        bool frame_names_file = false;
        if (const nlohmann::json* ps = helix::json_util::find_member(status, "print_stats")) {
            if (const nlohmann::json* file = helix::json_util::find_member(*ps, "filename");
                file && file->is_string()) {
                print_filename_ = file->get<std::string>();
                frame_names_file = true;
            }
            if (const nlohmann::json* total = helix::json_util::find_member(*ps, "total_duration");
                total && total->is_number()) {
                print_total_duration_ = total->get<double>();
            }
            if (const nlohmann::json* state = helix::json_util::find_member(*ps, "state");
                state && state->is_string()) {
                apply_print_state_locked(state->get<std::string>());
                frame_names_state = true;
            }
        }
        if (const nlohmann::json* manager =
                helix::json_util::find_member(status, "machine_state_manager");
            manager != nullptr) {
            if (const nlohmann::json* code = helix::json_util::find_member(*manager, "action_code");
                code != nullptr && code->is_number_integer()) {
                action_code_ = code->get<int>();
            }
        }
        if (const auto main_state = snapmaker::screws_tilt::main_state_from_status(status)) {
            main_state_ = *main_state;
            if (*main_state != snapmaker::nozzle_offset::kMainStateXyzOffsetCalibrate) {
                snapmaker::nozzle_offset::clear_exit_pending();
            }
        }

        apply_extension_locked(status, fx.changed);

        apply_extruders_locked(delta, fx);
        apply_active_tool_locked(delta, fx);

        apply_filament_detect_locked(delta, fx);

        apply_feed_channels_locked(delta, fx);

        apply_batch_state_locked(delta, fx);
        apply_working_slot_locked(fx);

        apply_print_task_config_locked(delta, fx);
        note_pause_records_locked(fx);
        fx.check_used_heads = used_heads_check_due_locked(frame_names_state, frame_names_file);
        fx.check_used_heads_file = print_filename_;
        fx.check_used_heads_print = print_generation_;

        apply_toolhead_sensors_locked(delta, fx);

        converge_locked(fx);
        finish_extension_locked(fx.changed);

        fx.official_repairs = official_flag_repairs_locked();
        fx.record_restores = record_restores_locked();

        // Another step of the feed ends an action that read as stuck.
        report_action_locked(fx.action, /*target_slot=*/-1,
                             std::to_string(system_info_.operation_phase));
    } // Release mutex_ before emitting event

    dispatch_effects(fx);
}

// What reaches outside mutex_: AmsState takes its own mutex and then ours, gcode and the UI queue
// must not run under either, and emit_event() reads the state again.
void AmsBackendSnapmaker::dispatch_effects(const FrameEffects& fx) {
    if (fx.port_present_changed) {
        AmsState::instance().set_active_tool_port_present(last_published_port_present_ != 0);
    }

    // The user is expected to pull filament out now: no runout dialog for it.
    for (int lane : fx.unloaded_lanes) {
        AmsState::instance().mark_slot_unloaded(lane);
    }

    // Asks whether the stored record still describes the spool that went in (#1710).
    for (int lane : fx.unverified_insert_lanes) {
        offer_same_spool(lane);
    }

    if (fx.batch_failed_head >= 0) {
        spdlog::warn("{} head {} reached '{}' — clearing the firmware batch interlock",
                     backend_log_tag(), fx.batch_failed_head, fx.batch_failed_state);
        end_firmware_batch();
    }

    dispatch_record_scripts(fx.official_repairs,
                            "is flagged official with no card behind it; rewriting the record "
                            "HelixScreen wrote to clear the flag");
    dispatch_record_scripts(fx.record_restores,
                            "record names no filament while the spool declared for it is still "
                            "in the feeder; writing the declaration back");

    if (fx.refeed_settled) {
        finish_refeed_wait();
    }

    if (fx.persist_running_records) {
        write_persisted_running_records();
    }

    if (fx.check_used_heads) {
        std::string file = fx.check_used_heads_file;
        if (file.empty()) {
            file = lv_subject_get_string(
                get_printer_state().print_state().get_print_filename_subject());
        }
        warn_unloaded_used_heads(file, fx.check_used_heads_print);
    }

    if (fx.changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

// Override layering

void AmsBackendSnapmaker::check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                                     const helix::ams::SpoolEvidence& observed) {
    // A first reading is the baseline, never a swap, even when the record was saved against
    // another spool.
    std::string old_fingerprint;
    const auto event =
        rfid_tracker_.observe(slot_index, fingerprint_from_evidence(observed), &old_fingerprint);
    if (event != helix::ams::FingerprintEvent::Changed) {
        if (event == helix::ams::FingerprintEvent::Baseline) {
            spdlog::debug("{} Slot {} baseline RFID fingerprint: {}", backend_log_tag(), slot_index,
                          fingerprint_from_evidence(observed));
        }
        return;
    }

    const auto verdict =
        helix::ams::classify_insert(evidence_from_fingerprint(old_fingerprint), observed);
    if (verdict != helix::ams::InsertVerdict::DifferentSpool) {
        spdlog::debug(
            "{} Slot {} RFID fingerprint changed {} -> {} ({}); record stands", backend_log_tag(),
            slot_index, old_fingerprint, fingerprint_from_evidence(observed),
            verdict == helix::ams::InsertVerdict::SameSpool ? "same spool" : "no evidence");
        return;
    }

    auto ovr_it = overrides_.find(slot_index);
    if (ovr_it == overrides_.end()) {
        spdlog::debug("{} Slot {} RFID fingerprint changed {} -> {} (no override to clear)",
                      backend_log_tag(), slot_index, old_fingerprint,
                      fingerprint_from_evidence(observed));
        return;
    }

    spdlog::info("{} Slot {} RFID fingerprint changed {} -> {}, clearing override "
                 "(different spool detected)",
                 backend_log_tag(), slot_index, old_fingerprint,
                 fingerprint_from_evidence(observed));

    (void)ovr_it; // erased inside clear_override_locked
    clear_override_locked(slot_index, &slot);
    AmsBackendSnapmaker::after_override_cleared_locked(slot_index, slot);
}

void AmsBackendSnapmaker::after_override_cleared_locked(int slot_index, SlotInfo& slot) {
    slot.spool_name = tag_product_line(lane_id(slot_index));
    // A feeder bay's index lies past the heads, the only slots with a tag reader and a sent record.
    if (slot_index >= kNumTools) {
        return;
    }
    forget_unechoed_edit_locked(static_cast<size_t>(slot_index));
    if (const auto tag = tag_readings_.find(slot_index); tag != tag_readings_.end()) {
        slot.multi_color_hexes = tag->second.multi_color_hexes;
    }
}

// Internal Helpers

std::vector<int> AmsBackendSnapmaker::task_routing(const std::vector<bool>& extruders_used,
                                                   const std::vector<int>& extruder_map) {
    // With no task the table reads a default identity, which would route a file wrongly.
    const bool task_configured =
        std::any_of(extruders_used.begin(), extruders_used.end(), [](bool b) { return b; });
    if (!task_configured) {
        return {};
    }
    return extruder_map;
}

std::vector<int> AmsBackendSnapmaker::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return task_routing(extruders_used_, extruder_map_table_);
}

std::vector<int> AmsBackendSnapmaker::last_print_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Answers after the task has ended, which is when a reprint asks.
    return last_task_extruder_map_;
}

std::string AmsBackendSnapmaker::build_preprint_gcode(const std::set<int>& tools_used,
                                                      const std::map<int, int>& remap) const {
    // Sent even when the routing is unknown: the firmware forgets it when each print ends.
    std::string gcode = preprint_gcode(tools_used, remap);
    const std::string unload = end_unload_gcode();
    if (!unload.empty())
        gcode += (gcode.empty() ? "" : "\n") + unload;
    return gcode;
}

std::string AmsBackendSnapmaker::used_extruders_line(const std::set<int>& heads) {
    std::string csv;
    for (int head : heads) {
        if (!csv.empty()) {
            csv += ',';
        }
        csv += std::to_string(head);
    }
    return fmt::format("SET_PRINT_USED_EXTRUDERS EXTRUDERS={}", csv);
}

std::string
AmsBackendSnapmaker::build_unrouted_preprint_gcode(const std::set<int>& tools_used) const {
    const helix::FirmwareRouting routing = default_routing();
    std::set<int> heads;
    bool map_at_default = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int t : tools_used) {
            const int head = routing.head(t);
            if (head < 0) {
                continue;
            }
            heads.insert(head);
            if (static_cast<size_t>(t) < extruder_map_table_.size() &&
                extruder_map_table_[static_cast<size_t>(t)] != head) {
                map_at_default = false;
            }
        }
    }
    const std::string unload = end_unload_gcode();
    if (heads.empty() || !map_at_default) {
        if (!map_at_default) {
            spdlog::warn("[Snapmaker] preprint: the firmware holds a non-default extruder map; "
                         "sending no used heads for an unrouted reprint");
        }
        return unload;
    }
    std::string gcode = used_extruders_line(heads);
    if (!unload.empty()) {
        gcode += "\n" + unload;
    }
    return gcode;
}

std::string AmsBackendSnapmaker::preprint_gcode(const std::set<int>& tools_used,
                                                const std::map<int, int>& remap) {
    if (tools_used.empty()) {
        return "";
    }

    // The table FilamentMapper::identity_filtered_remap() filters by, so the two agree on a tool's
    // default head.
    const helix::FirmwareRouting routing = default_routing();

    // A tool with no head is dropped: MAP_EXTRUDER=-1 passes the firmware's bounds check and
    // writes the table's last entry.
    std::map<int, int> resolved;
    for (int t : tools_used) {
        auto it = remap.find(t);
        const int head = (it != remap.end()) ? it->second : routing.head(t);
        if (head < 0) {
            spdlog::warn("[Snapmaker] preprint: tool {} has no head in the firmware routing - "
                         "leaving it out of the extruder map",
                         t);
            continue;
        }
        resolved[t] = head;
    }
    if (resolved.empty()) {
        return "";
    }

    std::vector<std::string> lines;

    // Every used tool, also one on its default head: the command sets one entry and nothing resets
    // the rest before the print, so an entry left out keeps the last print's head.
    for (const auto& [logical, physical] : resolved) {
        lines.push_back(fmt::format("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER={} MAP_EXTRUDER={}",
                                    logical, physical));
    }

    // Derived from the SAME resolution, so the two commands cannot disagree.
    std::set<int> used_heads;
    for (const auto& [logical, physical] : resolved) {
        (void)logical;
        used_heads.insert(physical);
    }

    lines.push_back(used_extruders_line(used_heads));

    // Join with newlines, no trailing newline.
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}

namespace {

/// The stock screen offers only these two vendors, and other Snapmaker tools compare the field.
std::pair<std::string, std::string> record_vendor_subtype(const SlotInfo& slot,
                                                          const std::string& kept_subtype = {}) {
    std::string vendor =
        is_product_line_vendor(slot.brand) ? std::string(kProductLineVendor) : "Generic";
    std::string subtype = is_known_subtype(slot.spool_name) ? slot.spool_name
                          : kept_subtype.empty()            ? "Basic"
                                                            : kept_subtype;
    return {std::move(vendor), std::move(subtype)};
}

} // namespace

std::string AmsBackendSnapmaker::build_filament_config_gcode(int head, const SlotInfo& slot,
                                                             bool force, RecordLines lines,
                                                             const std::string& kept_subtype,
                                                             int spool_id) {
    if (is_unset_task_field(slot.material) ||
        !IMoonrakerAPI::is_safe_material_param(slot.material)) {
        return {};
    }
    const auto [vendor, subtype] = record_vendor_subtype(slot, kept_subtype);
    std::string tail = spool_id > 0 ? fmt::format(" FILAMENT_SPOOL_ID={}", spool_id) : "";
    tail += force ? " FORCE=1" : "";
    // Color goes on its own line, as the stock screen sends it. SOFT=1 marks a type the firmware's
    // table has no row for; SOFT=0 would override a row that knows better, so it is never sent.
    const char* soft_arg = is_soft_material(slot.material) ? " SOFT=1" : "";
    const std::string identity =
        fmt::format("SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER={} VENDOR={} FILAMENT_TYPE={} "
                    "FILAMENT_SUBTYPE={}{}{}",
                    head, vendor, IMoonrakerAPI::gcode_param_value(slot.material),
                    IMoonrakerAPI::gcode_param_value(subtype), soft_arg, tail);
    // The alpha byte carries translucency; the firmware keeps it in
    // filament_color_rgba and filament_color_multi.alpha.
    const std::string color = fmt::format(
        "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER={} FILAMENT_COLOR_RGBA={:06X}{:02X}{}", head,
        slot.color_rgb & 0xFFFFFFu, helix::filament_alpha(slot.translucent), tail);
    switch (lines) {
    case RecordLines::Identity:
        return identity;
    case RecordLines::Color:
        return color;
    case RecordLines::Both:
        break;
    }
    return identity + "\n" + color;
}

std::optional<bool> AmsBackendSnapmaker::record_write_needs_force_locked(int head) const {
    const auto idx = static_cast<size_t>(head);
    if (!task_official_[idx].value_or(false)) {
        // A head SpoolLink holds a spool for refuses a plain write too.
        return task_spool_id_[idx].value_or(0) > 0;
    }
    // filament_official alone does not mean a tag: the Extended Firmware's filament_detect/set
    // sets it and a later clear leaves it. Only a card the reader saw keeps its record.
    if (tag_has_card_[idx].value_or(true)) {
        return std::nullopt;
    }
    return true;
}

bool AmsBackendSnapmaker::record_writes_held_locked(int head) const {
    // Every record write runs FLOW_RESET_K on its head, resetting its pressure advance, and the
    // firmware never refuses one mid-print.
    if (calibration_holds_heads_locked()) {
        return true;
    }
    bool printing = false;
    bool paused = false;
    if (print_state_) {
        printing = *print_state_ == "printing";
        paused = *print_state_ == "paused";
    } else if (get_printer_state().are_subjects_initialized()) {
        // RAW_PRINT_STATE_OK: until this backend's frames name a state, what the job does to the
        // heads.
        const PrintJobState job = get_printer_state().print_state().get_print_job_state();
        printing = job == PrintJobState::PRINTING;
        paused = job == PrintJobState::PAUSED;
    } else {
        // A state nobody has read may be a print: busy until one is read.
        return true;
    }
    if (printing) {
        return true;
    }
    if (paused) {
        // The runout reload: the firmware forgot the type with the filament, and the resume has to
        // write one anyway.
        const auto idx = static_cast<size_t>(head);
        return !(task_type_[idx] && is_unset_task_field(*task_type_[idx]));
    }
    return false;
}

std::string AmsBackendSnapmaker::kept_subtype_locked(int head, const SlotInfo& info) const {
    const auto idx = static_cast<size_t>(head);
    // The editor has no field for most product lines, so a save naming none says
    // nothing about the sub-type: an unchanged filament keeps the one it holds.
    if (!is_known_subtype(info.spool_name) && task_type_[idx] && task_subtype_[idx] &&
        !is_unset_task_field(*task_subtype_[idx]) &&
        helix::text_io::equals_ignore_case(*task_type_[idx], info.material) &&
        (!task_vendor_[idx] || helix::text_io::equals_ignore_case(
                                   *task_vendor_[idx], record_vendor_subtype(info).first))) {
        return *task_subtype_[idx];
    }
    return {};
}

std::optional<AmsBackendSnapmaker::RecordWrite>
AmsBackendSnapmaker::plan_record_write_locked(int head, const SlotInfo& info,
                                              bool material_declared) const {
    const auto idx = static_cast<size_t>(head);
    const std::optional<bool> needs_force = record_write_needs_force_locked(head);
    if (!needs_force) {
        spdlog::debug("{} head {} holds an RFID tag's record; leaving it to the tag",
                      backend_log_tag(), head);
        return std::nullopt;
    }
    if (!IMoonrakerAPI::is_safe_material_param(info.material)) {
        spdlog::warn("{} head {} material '{}' cannot be sent as a gcode parameter",
                     backend_log_tag(), head, info.material);
        return std::nullopt;
    }
    const int spool_id = spoollink_ ? std::max(info.spoolman_id, 0) : 0;
    if (task_spool_id_[idx].value_or(0) > 0 && task_type_[idx] && task_color_[idx] &&
        helix::text_io::equals_ignore_case(*task_type_[idx], info.material)) {
        // SpoolLink wrote this record, with the maker's own vendor and sub-type,
        // which record_vendor_subtype() would coarsen. Only a color goes out.
        if (*task_color_[idx] == (info.color_rgb & 0xFFFFFFu) &&
            task_translucent_[idx] == info.translucent) {
            return std::nullopt;
        }
        return RecordWrite{*needs_force, RecordLines::Color, {}, spool_id};
    }
    std::string kept_subtype = kept_subtype_locked(head, info);
    RecordLines lines = RecordLines::Both;
    // Every line runs FLOW_RESET_K on the head, so a save that leaves the
    // firmware's record standing sends nothing, forced head or not.
    if (!task_type_[idx].has_value()) {
        if (!material_declared) {
            return std::nullopt;
        }
    } else {
        const auto [vendor, subtype] = record_vendor_subtype(info, kept_subtype);
        const bool identity_differs =
            is_unset_task_field(*task_type_[idx]) ||
            !helix::text_io::equals_ignore_case(*task_type_[idx], info.material) ||
            (task_vendor_[idx] &&
             !helix::text_io::equals_ignore_case(*task_vendor_[idx], vendor)) ||
            (task_subtype_[idx] &&
             !helix::text_io::equals_ignore_case(*task_subtype_[idx], subtype));
        // A color not seen yet goes out beside an identity change, and
        // never alone.
        const bool color_known = task_color_[idx].has_value();
        const bool color_differs =
            color_known && (*task_color_[idx] != (info.color_rgb & 0xFFFFFFu) ||
                            task_translucent_[idx] != info.translucent);
        if (identity_differs && (color_differs || !color_known)) {
            lines = RecordLines::Both;
        } else if (identity_differs) {
            lines = RecordLines::Identity;
        } else if (color_differs) {
            lines = RecordLines::Color;
        } else {
            return std::nullopt;
        }
    }
    // An official head is rewritten whole, so no line leaves the flag.
    if (*needs_force) {
        lines = RecordLines::Both;
    }
    return RecordWrite{*needs_force, lines, std::move(kept_subtype), spool_id};
}

bool AmsBackendSnapmaker::calibration_holds_heads_locked() const {
    return main_state_ && *main_state_ == snapmaker::nozzle_offset::kMainStateXyzOffsetCalibrate;
}

bool AmsBackendSnapmaker::heads_free_locked() const {
    if (calibration_holds_heads_locked()) {
        return false;
    }
    return print_state_ && *print_state_ != "printing" && *print_state_ != "paused";
}

std::vector<std::pair<int, std::string>> AmsBackendSnapmaker::official_flag_repairs_locked() {
    std::vector<std::pair<int, std::string>> out;
    // A forced rewrite runs FLOW_RESET_K, so it waits for a print state this
    // backend has read itself and that holds no head.
    if (system_info_.units.empty() || !heads_free_locked()) {
        return out;
    }
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        // SpoolLink flags the heads it fills official itself.
        if (official_repair_sent_[idx] || task_spool_id_[idx].value_or(0) > 0) {
            continue;
        }
        // A filled entry with no card, on a channel that has shown none this session, is an API
        // write's. An empty entry is also what a reader that is off reports for a real spool.
        if (!task_official_[idx].value_or(false) || !tag_names_identity_[idx].value_or(false) ||
            !tag_has_card_[idx].has_value() || *tag_has_card_[idx] || card_seen_[idx]) {
            continue;
        }
        // A record naming anything but this backend's own edit is another writer's choice.
        const auto& sent = sent_record_[idx];
        if (!sent || !task_type_[idx] ||
            !helix::text_io::equals_ignore_case(*task_type_[idx], sent->material)) {
            continue;
        }
        if (task_color_[idx] && *task_color_[idx] != sent->color_rgb) {
            continue;
        }
        const SlotInfo* slot = system_info_.units[0].get_slot(head);
        if (!slot) {
            continue;
        }
        std::string gcode = build_filament_config_gcode(
            head, *slot, /*force=*/true, RecordLines::Both, kept_subtype_locked(head, *slot));
        if (gcode.empty()) {
            continue;
        }
        official_repair_sent_[idx] = true;
        out.emplace_back(head, std::move(gcode));
    }
    return out;
}

std::vector<std::pair<int, std::string>> AmsBackendSnapmaker::record_restores_locked() {
    std::vector<std::pair<int, std::string>> out;
    // Every write runs FLOW_RESET_K on its head.
    if (system_info_.units.empty() || !heads_free_locked() || batch_.active) {
        return out;
    }
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        if (!task_type_[idx]) {
            continue;
        }
        if (!is_unset_task_field(*task_type_[idx])) {
            record_restore_sent_[idx] = false;
            record_restores_made_[idx] = 0;
            continue;
        }
        // A write the record never echoed was overtaken by a clear the
        // firmware queued before it: past the settle time it goes again.
        if (record_restore_sent_[idx] &&
            (record_restores_made_[idx] >= kMaxRecordRestores ||
             std::chrono::steady_clock::now() - record_restore_sent_at_[idx] <
                 kRecordRestoreSettle)) {
            continue;
        }
        // A read still pending may yet name a different spool than the
        // declaration.
        if (insert_since_declaration_[idx] || pending_insert_passes_[idx] > 0) {
            continue;
        }
        // The cleared record does not say the spool left: unload-at-end leaves it in the feeder. A
        // spool that went in since is one nobody has named.
        const bool spool_in_lane =
            (feed_presence_seen_[idx] && port_sensor_filament_present_[idx]) ||
            head_loaded_locked(head);
        if (!spool_in_lane ||
            helix::snapmaker::channel_state_in_progress(channel_snapshots_[idx].state)) {
            continue;
        }
        // The lane record copies every type the firmware states, so a type alone is no reason to
        // rewrite the head: only one an edit or a Spoolman link named, or an edit not stated yet.
        if (unechoed_edit_locked(head) == nullptr) {
            const auto ovr = overrides_.find(head);
            if (ovr == overrides_.end() || ovr->second.material.empty() ||
                !record_names_spool(ovr->second)) {
                continue;
            }
        }
        std::string gcode = unset_record_restore_locked(head);
        if (gcode.empty()) {
            continue;
        }
        if (record_restore_sent_[idx]) {
            spdlog::info("{} head {} record still names no filament {}s after write {} of {}; "
                         "writing the declaration again",
                         backend_log_tag(), head, kRecordRestoreSettle.count(),
                         record_restores_made_[idx], kMaxRecordRestores);
        }
        note_record_written_locked(idx);
        out.emplace_back(head, std::move(gcode));
    }
    return out;
}

void AmsBackendSnapmaker::note_record_written_locked(size_t idx) {
    record_restore_sent_[idx] = true;
    record_restore_sent_at_[idx] = std::chrono::steady_clock::now();
    ++record_restores_made_[idx];
}

const AmsBackendSnapmaker::SentRecord* AmsBackendSnapmaker::unechoed_edit_locked(int head) const {
    const auto& sent = sent_record_[static_cast<size_t>(head)];
    return sent && sent->unechoed ? &*sent : nullptr;
}

void AmsBackendSnapmaker::settle_unechoed_edit_locked(size_t idx) {
    auto& sent = sent_record_[idx];
    if (!sent || !sent->unechoed || !task_type_[idx] || is_unset_task_field(*task_type_[idx])) {
        return;
    }
    const std::string& type = *task_type_[idx];
    if (helix::text_io::equals_ignore_case(type, sent->material)) {
        if (!task_color_[idx] ||
            (*task_color_[idx] == sent->color_rgb && task_translucent_[idx] == sent->translucent)) {
            sent->unechoed = false;
        }
        return;
    }
    if (!helix::text_io::equals_ignore_case(type, sent->replaced_material)) {
        spdlog::debug("{} head {} record names {} over the unechoed edit {}; the edit stands down",
                      backend_log_tag(), idx, type, sent->material);
        sent->unechoed = false;
    }
}

void AmsBackendSnapmaker::forget_unechoed_edit_locked(size_t idx) {
    if (auto& sent = sent_record_[idx]) {
        sent->unechoed = false;
    }
}

std::string AmsBackendSnapmaker::unset_record_restore_locked(int head) const {
    const auto idx = static_cast<size_t>(head);
    if (!task_type_[idx].has_value() || !is_unset_task_field(*task_type_[idx])) {
        return {};
    }
    const std::optional<bool> needs_force = record_write_needs_force_locked(head);
    if (!needs_force) {
        return {};
    }
    const SlotInfo* slot =
        system_info_.units.empty() ? nullptr : system_info_.units[0].get_slot(head);
    if (!slot) {
        return {};
    }
    // The edit the firmware has not stated yet, else what it last stated itself.
    SlotInfo restore = *slot;
    if (const SentRecord* edit = unechoed_edit_locked(head)) {
        restore.material = edit->material;
        restore.color_rgb = edit->color_rgb;
        restore.translucent = edit->translucent;
    } else if (const auto ovr = overrides_.find(head); ovr != overrides_.end()) {
        if (!ovr->second.material.empty()) {
            restore.material = ovr->second.material;
        }
        if (ovr->second.color_set) {
            restore.color_rgb = ovr->second.color_rgb;
            // The reset record reads FF; the record kept the alpha.
            restore.translucent = ovr->second.translucent.value_or(slot->translucent);
        }
    }
    // The reset dropped SpoolLink's id too. A seated card brings its own spool back, and filament
    // that went in since may be another spool's, so its use is not charged here.
    const int linked =
        spoollink_ && !insert_since_declaration_[idx] ? record_spool_locked(head) : 0;
    const int spool_id = card_spool_[idx] == 0 || card_spool_[idx] == linked ? linked : 0;
    return build_filament_config_gcode(head, restore, *needs_force, RecordLines::Both, {},
                                       spool_id);
}

void AmsBackendSnapmaker::dispatch_record_scripts(
    const std::vector<std::pair<int, std::string>>& writes, const char* why) {
    if (!api_) {
        return;
    }
    const char* tag = backend_log_tag();
    for (const auto& [head, gcode] : writes) {
        spdlog::info("{} head {} {}", tag, head, why);
        api_->execute_gcode(
            gcode,
            [tag, h = head]() { spdlog::debug("{} head {} filament record written", tag, h); },
            [tag, h = head](const MoonrakerError& err) {
                spdlog::warn("{} head {} filament record write failed: {}", tag, h, err.message);
            },
            /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
            /*caller_surfaces_errors=*/false);
    }
}

std::vector<std::pair<int, std::string>>
AmsBackendSnapmaker::resume_record_repairs_locked(int active_slot) const {
    // extruders_used can read all false mid-print, so the heads the task
    // routes to are taken from its map as well, alongside the head paused on.
    std::array<bool, kNumTools> used{};
    for (size_t i = 0; i < extruders_used_.size() && i < used.size(); ++i) {
        used[i] = extruders_used_[i];
    }
    for (const int head : last_task_extruder_map_) {
        if (head >= 0 && head < kNumTools) {
            used[static_cast<size_t>(head)] = true;
        }
    }
    if (active_slot >= 0 && active_slot < kNumTools) {
        used[static_cast<size_t>(active_slot)] = true;
    }
    std::vector<std::pair<int, std::string>> out;
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        if (!used[idx]) {
            continue;
        }
        std::string gcode = unset_record_restore_locked(head);
        if (gcode.empty()) {
            continue;
        }
        spdlog::info("{} prepare_for_resume: head {} has no firmware filament type; "
                     "restoring {} before RESUME",
                     backend_log_tag(), head, system_info_.units[0].get_slot(head)->material);
        out.emplace_back(head, std::move(gcode));
    }
    return out;
}

void AmsBackendSnapmaker::send_resume_repairs_then(std::vector<std::pair<int, std::string>> repairs,
                                                   std::function<void()> next) {
    if (repairs.empty() || !api_) {
        next();
        return;
    }
    // One head per request, in order: a head the firmware refuses must not
    // drop the heads after it.
    const auto [head, gcode] = repairs.front();
    repairs.erase(repairs.begin());
    auto tok = lifetime_.token();
    const char* tag = backend_log_tag();
    auto rest = std::make_shared<std::vector<std::pair<int, std::string>>>(std::move(repairs));
    auto after = [this, tok, rest, next]() mutable {
        tok.defer("AmsBackendSnapmaker::send_resume_repairs_then",
                  [this, rest, next = std::move(next)]() mutable {
                      send_resume_repairs_then(std::move(*rest), std::move(next));
                  });
    };
    api_->execute_gcode(
        gcode, [after]() mutable { after(); },
        [after, tag, head = head](const MoonrakerError& err) mutable {
            spdlog::warn("{} prepare_for_resume: head {} filament record repair failed: {}", tag,
                         head, err.message);
            after();
        },
        // RESUME reports the refusal this repair failed to prevent.
        /*timeout_ms=*/0, /*silent=*/true, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

// A feeder failure that pauses a print waits on the user, so it blocks and offers the ways on;
// idle, it answers the command the user just sent.
std::optional<helix::ErrorEvent>
AmsBackendSnapmaker::classify_coded_fault(const std::string& raw_line,
                                          const helix::ClassifyContext& ctx) const {
    const auto code = snapmaker::decode_exception_code(raw_line);
    if (!code) {
        return std::nullopt;
    }
    const auto worded = snapmaker::word_fault(*code);
    if (!worded) {
        return std::nullopt;
    }
    auto e = helix::faultcodes::classify(get_printer_state().get_discovery(), raw_line);
    if (!e) {
        return std::nullopt;
    }
    e->title = worded->summary;
    e->detail = worded->detail;
    e->runout_lane = snapmaker::runout_head(*code);
    const bool job_waits = ctx.is_printing || ctx.is_paused || ctx.is_job_paused;
    // The firmware replays an old runout on every reconnect. With no job waiting it is a leftover;
    // a live idle one is the filament sensor's own notice.
    if (e->runout_lane >= 0 && !job_waits) {
        e->leftover = true;
        return e;
    }
    if (code->id != snapmaker::kFeedingModuleId) {
        return e;
    }
    e->command_refusal = !job_waits;
    if (!job_waits ||
        snapmaker::severity_of(code->level) == snapmaker::ExceptionSeverity::Informational) {
        return e;
    }
    // The way on is the same operation again; Resume refuses until the head reports a finished
    // load. A fault with no retry or no head leaves it to the Filament panel.
    const auto retry = snapmaker::feed_retry(*code);
    const bool head_known = code->index >= 0 && code->index < kNumTools;
    helix::RecoveryAction load_again{lv_tr("Open Filament"), "",
                                     "ams_backend_snapmaker::feed_retry", "primary"};
    load_again.guided_flow = helix::kOpenFilamentFlowId;
    if (head_known && retry != snapmaker::FeedRetry::None) {
        const bool load = retry == snapmaker::FeedRetry::Load;
        load_again.label = load ? lv_tr("Load") : lv_tr("Unload");
        load_again.guided_flow = load ? helix::kLoadLaneFlowId : helix::kUnloadLaneFlowId;
        load_again.lane = code->index;
    }
    helix::RecoveryAction cancel{lv_tr("Cancel Print"), "",
                                 "ams_backend_snapmaker::feed_cancel_print", "danger"};
    cancel.guided_flow = helix::kCancelPrintFlowId;
    e->recovery_actions = {std::move(load_again),
                           std::move(cancel),
                           {lv_tr("Close"), "", "ams_backend_snapmaker::feed_dismiss"}};
    e->severity = helix::ErrorSeverity::CRITICAL;
    e->sticky = true;
    return e;
}

// A used head whose record names no type: `e<N> not edit filament`, raised by
// INNER_CHECK_AND_RELOAD_FILAMENT_INFO on RESUME.
std::optional<helix::ErrorEvent>
AmsBackendSnapmaker::classify_error(const std::string& raw_line,
                                    const helix::ClassifyContext& ctx) const {
    if (!helix::is_bang_line(raw_line)) {
        return std::nullopt;
    }
    if (auto coded = classify_coded_fault(raw_line, ctx)) {
        return coded;
    }

    // Only meaningful against a job the user is trying to continue. Echoing the
    // words into the console on an idle machine earns no modal.
    if (!ctx.is_paused && !ctx.is_printing) {
        return std::nullopt;
    }

    // Klipper's wording, verbatim: "e<N> not edit filament".
    const std::string detail = helix::strip_bang_prefix(raw_line);
    static constexpr std::string_view kSuffix = " not edit filament";
    if (detail.empty() || detail.front() != 'e') {
        return std::nullopt;
    }
    const auto suffix_pos = detail.find(kSuffix);
    if (suffix_pos == std::string::npos || suffix_pos < 2) {
        return std::nullopt;
    }
    const std::string digits = detail.substr(1, suffix_pos - 1);
    if (!is_parsable_index(digits)) {
        return std::nullopt;
    }

    // Firmware counts extruders from 0; every slot number the user reads is
    // 1-based, matching the machine's own labels and the slicer's filament list.
    const auto parsed_slot_no = helix::text_io::parse_leading<int>(digits);
    if (!parsed_slot_no) {
        return std::nullopt;
    }
    const int slot = *parsed_slot_no + 1;

    // No log here: the router asks this ahead of the `!!` copy too, and logs
    // the classified event when it presents it.

    // The user has to choose the type, so the text carries the fix. Resume would only be refused
    // again.
    std::vector<helix::RecoveryAction> actions;
    actions.push_back(
        {lv_tr("OK"), "", "ams_backend_snapmaker::not_edit_filament_dismiss", "", false});

    helix::ErrorEvent e = helix::make_ams_fault_event(
        helix::ErrorSource::SNAPMAKER, lv_tr("Filament not set"),
        fmt::format(lv_tr("Slot {} has no filament type set, so the printer will not resume. "
                          "Set its material in the filament panel, then resume the print."),
                    slot),
        std::move(actions));
    // make_ams_fault_event leaves raw_detail empty; the router's cross-source
    // dedup matches on the firmware's untranslated wording, not our sentence.
    e.raw_detail = detail;
    // The resume caller's own report would be the raw firmware words.
    e.command_refusal = true;
    return e;
}

namespace {
bool head_is_soft(const std::vector<bool>& soft, size_t head) {
    return head < soft.size() && soft[head];
}

/// The saved list for the toolheads the firmware reports. A soft head goes out as 0, since the end
/// macro trusts the firmware's own soft flag; the saved bit stays for a later rigid spool.
std::vector<bool> end_unload_list(const snapmaker::PrintPreferences& p,
                                  const std::vector<bool>& soft) {
    std::vector<bool> list(p.end_unload_filament.size());
    for (size_t t = 0; t < list.size(); ++t) {
        list[t] = SettingsManager::instance().get_end_of_print_unload_tool(static_cast<int>(t)) &&
                  !head_is_soft(soft, t);
    }
    return list;
}

constexpr std::string_view kEndUnloadPrefix = "snapmaker_end_unload_t";

/// The tool number at the end of an action id that starts with @p prefix;
/// nullopt when the id has another prefix or no number.
std::optional<size_t> tool_from_action_id(std::string_view prefix, const std::string& action_id) {
    if (action_id.rfind(prefix, 0) != 0) {
        return std::nullopt;
    }
    const std::string suffix = action_id.substr(prefix.size());
    // Malformed ids stop here: a suffix that is not a parsable index names
    // no tool.
    if (!is_parsable_index(suffix)) {
        return std::nullopt;
    }
    const auto parsed = helix::text_io::parse_leading<unsigned long>(suffix);
    if (!parsed) {
        return std::nullopt;
    }
    return static_cast<size_t>(*parsed);
}

} // namespace

std::vector<bool> AmsBackendSnapmaker::soft_heads() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<bool> soft(kNumTools, false);
    for (int i = 0; i < kNumTools; ++i) {
        const auto idx = static_cast<size_t>(i);
        const SlotInfo* slot =
            system_info_.units.empty() ? nullptr : system_info_.units[0].get_slot(i);
        soft[idx] = (idx < print_preferences_.filament_soft.size() &&
                     print_preferences_.filament_soft[idx]) ||
                    (slot != nullptr && is_soft_material(slot->material));
    }
    return soft;
}

std::vector<helix::printer::DeviceSection> AmsBackendSnapmaker::get_device_sections() const {
    using helix::printer::DeviceSection;
    std::vector<DeviceSection> out;
    // Nothing reported yet - an empty section is worse than none.
    if (!print_preferences().empty() || auto_load_reported()) {
        out.push_back(helix::printer::device_section(kPrintPrefsSection, 50, ""));
    }
    return out;
}

std::vector<helix::printer::DeviceAction> AmsBackendSnapmaker::get_device_actions() const {
    using helix::printer::ActionType;
    using helix::printer::DeviceAction;

    // A copy taken under mutex_: every status frame rewrites the member.
    const auto p = print_preferences();
    std::vector<DeviceAction> out;

    auto add_toggle = [&](const char* id, const char* label, bool value) {
        out.push_back(DeviceAction::toggle(id, label, kPrintPrefsSection, value));
    };

    // Only settings the firmware has reported become actions: a toggle whose
    // state is unknown renders off and invites "changing" it to its own value.
    if (p.replenish_ignore_color) {
        add_toggle("snapmaker_replenish_ignore_color", TR_NOOP("Replenish ignores color"),
                   *p.replenish_ignore_color);
    }
    if (p.filament_entangle_detect) {
        add_toggle("snapmaker_entangle_detect", TR_NOOP("Detect filament tangles"),
                   *p.filament_entangle_detect);
    }
    if (p.filament_entangle_sen) {
        out.push_back(DeviceAction::dropdown("snapmaker_entangle_sen", "Tangle sensitivity",
                                             kPrintPrefsSection, {"low", "medium", "high"},
                                             std::string(*p.filament_entangle_sen)));
    }
    if (p.end_led_turn_off) {
        add_toggle("snapmaker_end_led_off", TR_NOOP("Turn LED off when the print ends"),
                   *p.end_led_turn_off);
    }
    // The firmware's list says how many heads there are; the values are the
    // saved choice, because the firmware clears its own when a print ends.
    const auto soft = soft_heads();
    const auto saved = end_unload_list(p, soft);
    for (size_t t = 0; t < saved.size(); ++t) {
        // Copy out as bool: indexing a const vector<bool> yields a standard-library
        // proxy type on some platforms, not bool, and the UI casts the value back to bool.
        const bool unload = saved[t];
        const int tool = static_cast<int>(t);
        DeviceAction a = DeviceAction::toggle("snapmaker_end_unload_t" + std::to_string(t),
                                              "Unload at end", kPrintPrefsSection, unload);
        a.slot_index = static_cast<int>(t);
        a.tool_index = tool;
        if (head_is_soft(soft, t)) {
            a.enabled = false;
            a.disable_reason = TR_NOOP("Soft filament is never unloaded");
        }
        out.push_back(std::move(a));
    }

    append_auto_load_actions(out);

    return out;
}

std::string AmsBackendSnapmaker::build_preference_gcode(const std::string& action_id,
                                                        const std::any& value) const {
    snapmaker::PrintPreferences changes;

    // A value of the wrong type reads as absent and is refused.
    if (action_id == "snapmaker_replenish_ignore_color") {
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        if (!err) {
            return {};
        }
        changes.replenish_ignore_color = v;
    } else if (action_id == "snapmaker_entangle_detect") {
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        if (!err) {
            return {};
        }
        changes.filament_entangle_detect = v;
    } else if (action_id == "snapmaker_end_led_off") {
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        if (!err) {
            return {};
        }
        changes.end_led_turn_off = v;
    } else if (action_id == "snapmaker_entangle_sen") {
        const auto [v, err] = printer::device_action_value<std::string>(value, "sensitivity");
        if (!err) {
            return {};
        }
        changes.filament_entangle_sen = v;
    } else if (const auto tool = tool_from_action_id(kEndUnloadPrefix, action_id)) {
        // The command takes the whole list. The firmware's own lags a tap behind and is cleared
        // when a print ends, so the saved one is sent.
        const auto prefs = print_preferences();
        // A tool past the reported list is a stale id from before the firmware
        // reported fewer toolheads.
        if (*tool >= prefs.end_unload_filament.size()) {
            return {};
        }
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        // The end macro skips a soft-filament head, so turning it on would
        // promise an unload that never happens.
        const auto soft = soft_heads();
        if (!err || (v && head_is_soft(soft, *tool))) {
            return {};
        }
        auto list = end_unload_list(prefs, soft);
        list[*tool] = v;
        changes.end_unload_filament = std::move(list);
    } else if (const auto head = tool_from_action_id(kAutoLoadActionPrefix, action_id)) {
        return auto_load_gcode(*head, value);
    } else {
        return {};
    }
    return snapmaker::write_print_preferences_gcode(changes);
}

AmsError AmsBackendSnapmaker::do_execute_device_action(const std::string& action_id,
                                                       const std::any& value) {
    const std::string gcode = build_preference_gcode(action_id, value);
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported(action_id);
    }
    if (const auto tool = tool_from_action_id(kEndUnloadPrefix, action_id)) {
        // The saved choice is what every print start sends, so it is written
        // whether or not the firmware can take it now.
        SettingsManager::instance().set_end_of_print_unload_tool(
            static_cast<int>(*tool), printer::device_action_value<bool>(value, "setting").first);
        // The firmware refuses END_UNLOAD_FILAMENT while printing or paused
        // unless FORCE=1, which we do not pass; the next print start carries it.
        bool heads_free = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            heads_free = heads_free_locked();
        }
        if (!heads_free) {
            spdlog::info("[AMS Snapmaker] Unload at end for T{} saved; sent at the next print "
                         "start",
                         *tool);
            return AmsErrorHelper::success();
        }
    }
    return execute_gcode(gcode);
}

namespace {

/// The failure a nozzle change that was answered reports. @p reason is the
/// firmware's or the transport's words, empty when neither gave any.
AmsError nozzle_refusal(const std::string& reason) {
    AmsError error = AmsErrorHelper::command_failed(snapmaker::nozzle::kMethod, reason);
    error.user_msg = reason.empty()
                         ? std::string(lv_tr("Nozzle not changed: the printer did not confirm it"))
                         : fmt::format(fmt::runtime(lv_tr("Nozzle not changed: {}")), reason);
    error.suggestion.clear();
    return error;
}

} // namespace

AmsError AmsBackendSnapmaker::change_nozzle(const nlohmann::json& params,
                                            DeviceActionDone on_done) {
    namespace nozzle = snapmaker::nozzle;
    if (!client_) {
        return AmsErrorHelper::not_connected("No Moonraker client");
    }
    const int head = helix::json_util::safe_int(params, "extruder", -1);
    if (head < 0 || static_cast<size_t>(head) >= nozzle_change_in_flight_.size()) {
        return AmsErrorHelper::not_supported(nozzle::kMethod);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (nozzle_change_in_flight_[static_cast<size_t>(head)]) {
            return AmsErrorHelper::busy("a nozzle change");
        }
        nozzle_change_in_flight_[static_cast<size_t>(head)] = true;
    }
    emit_event(EVENT_STATE_CHANGED);
    spdlog::info("[AMS Snapmaker] Changing T{}'s nozzle: {}", head, params.dump());

    // Both callbacks run on the main thread, and not at all once the backend is gone.
    client_->send_jsonrpc(
        nozzle::kMethod, params,
        lifetime_.bg_cb("AmsBackendSnapmaker::nozzle_change.reply",
                        [this, head, params, on_done](const nlohmann::json& response) {
                            const nozzle::Reply reply = nozzle::read_reply(response);
                            finish_nozzle_change(head);
                            switch (reply.kind) {
                            case nozzle::ReplyKind::Accepted:
                                spdlog::info("[AMS Snapmaker] Nozzle change accepted for T{}",
                                             head);
                                if (on_done) {
                                    on_done(AmsErrorHelper::success());
                                }
                                break;
                            case nozzle::ReplyKind::Refused:
                                nozzle_change_failed(nozzle_refusal(reply.message), on_done);
                                break;
                            case nozzle::ReplyKind::Unexpected:
                                spdlog::warn("[AMS Snapmaker] Unexpected nozzle change reply: {}",
                                             response.dump());
                                nozzle_change_failed(nozzle_refusal({}), on_done);
                                break;
                            }
                        }),
        lifetime_.bg_cb("AmsBackendSnapmaker::nozzle_change.error",
                        [this, head, on_done](const MoonrakerError& err) {
                            finish_nozzle_change(head);
                            const bool no_answer = err.type == MoonrakerErrorType::TIMEOUT ||
                                                   err.type == MoonrakerErrorType::CONNECTION_LOST;
                            nozzle_change_failed(no_answer
                                                     ? AmsErrorHelper::timeout(nozzle::kMethod)
                                                     : nozzle_refusal(err.message),
                                                 on_done);
                        }),
        nozzle::kTimeoutMs, /*silent=*/true);
    return AmsErrorHelper::success();
}

void AmsBackendSnapmaker::finish_nozzle_change(int head) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nozzle_change_in_flight_[static_cast<size_t>(head)] = false;
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendSnapmaker::nozzle_change_failed(const AmsError& error,
                                               const DeviceActionDone& on_done) {
    if (on_done) {
        on_done(error);
    } else {
        helix::ui::notify_ams_error(error);
    }
    emit_event(EVENT_STATE_CHANGED);
}

helix::printer::EndlessSpoolCapabilities
AmsBackendSnapmaker::get_endless_spool_capabilities() const {
    using namespace helix::printer;
    // The firmware's auto-replenish picks the backup head itself; until it has
    // reported the flag, the feature's state is unknown and nothing is offered.
    const auto replenish = print_preferences().auto_replenish;
    if (!replenish) {
        return {};
    }
    return {.availability = EndlessSpoolAvailability::Available,
            .enabled = *replenish ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off,
            .editability = EndlessSpoolEditability::ReadOnly,
            .restriction = EndlessSpoolRestriction::FirmwareManaged,
            .switchable = true};
}

// Running filament records, persisted per printer

namespace {

constexpr const char* kRunningRecordsKey = "snapmaker/running_records";

nlohmann::json record_to_json(const helix::runout_other_head::FilamentRecord& r) {
    helix::json_util::ObjectBuilder record;
    record.add("vendor", r.vendor)
        .add("type", r.type)
        .add("subtype", r.subtype)
        .add_strings("colors", r.colors)
        .add("alpha", r.alpha)
        .add("multi_mode", r.multi_mode);
    return record.build();
}

std::optional<helix::runout_other_head::FilamentRecord> record_from_json(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    helix::runout_other_head::FilamentRecord r;
    r.vendor = helix::json_util::safe_string(j, "vendor", "");
    r.type = helix::json_util::safe_string(j, "type", "");
    r.subtype = helix::json_util::safe_string(j, "subtype", "");
    r.alpha = helix::json_util::safe_int(j, "alpha", 0xFF);
    r.multi_mode = helix::json_util::safe_int(j, "multi_mode", 0);
    if (const nlohmann::json* colors = helix::json_util::find_member(j, "colors");
        colors && colors->is_array()) {
        for (const auto& c : *colors) {
            if (c.is_string()) {
                r.colors.push_back(c.get<std::string>());
            }
        }
    }
    if (r.vendor.empty() || r.type.empty()) {
        return std::nullopt;
    }
    return r;
}

} // namespace

std::optional<AmsBackendSnapmaker::PersistedRunningRecords>
AmsBackendSnapmaker::read_persisted_running_records() {
    const helix::Config* config = helix::Config::get_instance();
    if (!config) {
        return std::nullopt;
    }
    const nlohmann::json* j = config->try_get_json(config->df() + kRunningRecordsKey);
    if (!j || !j->is_object()) {
        return std::nullopt;
    }
    PersistedRunningRecords saved;
    saved.file = helix::json_util::safe_string(*j, "file", "");
    saved.total_duration = helix::json_util::safe_double(*j, "total_duration", 0.0);
    if (saved.file.empty()) {
        return std::nullopt;
    }
    if (const nlohmann::json* heads = helix::json_util::find_member(*j, "heads");
        heads && heads->is_array()) {
        for (size_t i = 0; i < heads->size() && i < saved.records.size(); ++i) {
            saved.records[i] = record_from_json((*heads)[i]);
        }
    }
    return saved;
}

void AmsBackendSnapmaker::store_persisted_running_records(
    const std::optional<PersistedRunningRecords>& saved) {
    helix::Config* config = helix::Config::get_instance();
    if (!config) {
        return;
    }
    const std::string key = config->df() + kRunningRecordsKey;
    if (!saved) {
        if (!config->exists(key)) {
            return;
        }
        config->set<nlohmann::json>(key, nullptr);
    } else {
        nlohmann::json heads = nlohmann::json::array();
        for (const auto& r : saved->records) {
            heads.push_back(r ? record_to_json(*r) : nlohmann::json(nullptr));
        }
        helix::json_util::ObjectBuilder doc;
        doc.add("file", saved->file)
            .add("total_duration", saved->total_duration)
            .add("heads", std::move(heads));
        config->set<nlohmann::json>(key, doc.build());
    }
    config->save();
}

std::optional<helix::runout_other_head::FilamentRecord>
AmsBackendSnapmaker::task_record_locked(int head) const {
    // The record Auto-Replenish compares: vendor, type, subtype and color
    // record. A head whose vendor or type reads NONE is never a candidate.
    const auto idx = static_cast<size_t>(head);
    const auto& multi = task_color_multi_[idx];
    if (!task_vendor_[idx] || is_unset_task_field(*task_vendor_[idx]) || !task_type_[idx] ||
        is_unset_task_field(*task_type_[idx]) || !multi) {
        return std::nullopt;
    }
    return helix::runout_other_head::FilamentRecord{.vendor = *task_vendor_[idx],
                                                    .type = *task_type_[idx],
                                                    .subtype =
                                                        task_subtype_[idx].value_or(std::string{}),
                                                    .colors = multi->colors,
                                                    .alpha = multi->alpha,
                                                    .multi_mode = multi->mode};
}

void AmsBackendSnapmaker::note_pause_records_locked(FrameEffects& fx) {
    if (!persisted_records_read_) {
        persisted_records_read_ = true;
        persisted_records_ = read_persisted_running_records();
    }
    if (!print_in_progress_locked()) {
        running_records_.fill(std::nullopt);
        pause_records_.fill(std::nullopt);
        // Only a reported state ends the print: a frame before the first
        // print_stats says nothing about it.
        if (print_state_ && persisted_records_) {
            persisted_records_.reset();
            fx.persist_running_records = true;
        }
        return;
    }
    const bool paused = *print_state_ == "paused";
    if (paused && persisted_records_ &&
        std::none_of(running_records_.begin(), running_records_.end(),
                     [](const auto& r) { return r.has_value(); })) {
        // A process that starts into the pause never saw the print run. What an
        // earlier one saw stands in, if it saw this print.
        const auto& saved = *persisted_records_;
        if (!print_filename_.empty() && saved.file == print_filename_ && print_total_duration_ &&
            *print_total_duration_ >= saved.total_duration) {
            running_records_ = saved.records;
            spdlog::info("{} Recovered the running filament records of '{}' from before a restart",
                         backend_log_tag(), saved.file);
        }
    }
    bool running_changed = false;
    for (int i = 0; i < kNumTools; ++i) {
        const auto idx = static_cast<size_t>(i);
        if (!paused) {
            pause_records_[idx].reset();
            if (auto record = task_record_locked(i)) {
                if (!(running_records_[idx] == record)) {
                    running_changed = true;
                }
                running_records_[idx] = std::move(record);
            }
            continue;
        }
        auto& kept = pause_records_[idx];
        if (!kept) {
            kept = running_records_[idx] ? running_records_[idx] : task_record_locked(i);
        }
    }
    if (running_changed && !print_filename_.empty()) {
        persisted_records_ = PersistedRunningRecords{
            .file = print_filename_,
            .total_duration = print_total_duration_.value_or(0.0),
            .records = running_records_,
        };
        fx.persist_running_records = true;
    }
}

void AmsBackendSnapmaker::write_persisted_running_records() {
    std::optional<PersistedRunningRecords> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = persisted_records_;
    }
    store_persisted_running_records(snapshot);
}

std::optional<helix::runout_other_head::RunoutFacts>
AmsBackendSnapmaker::runout_other_head_facts(int runout_head) const {
    namespace roh = helix::runout_other_head;
    if (runout_head < 0 || runout_head >= kNumTools) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    roh::RunoutFacts facts;
    facts.runout_head = runout_head;
    facts.paused = print_state_ && *print_state_ == "paused";
    facts.active_head = system_info_.current_tool;
    facts.auto_switch_enabled = print_preferences_.auto_replenish;
    const auto& kept = pause_records_[static_cast<size_t>(runout_head)];
    facts.original = kept ? kept : task_record_locked(runout_head);
    facts.routing = extruder_map_table_;
    // RESUME refuses while the action code is not IDLE, which covers the heat, purge and clean of
    // a resume or of the firmware's own Auto-Replenish, with the print still paused.
    facts.printer_busy = facts.paused && action_code_ && *action_code_ != kActionCodeIdle;
    for (int i = 0; i < kNumTools; ++i) {
        const auto& snap = channel_snapshots_[static_cast<size_t>(i)];
        const auto& ext = extruder_states_[static_cast<size_t>(i)];
        roh::HeadFacts h;
        h.head = i;
        h.nozzle_diameter = ext.nozzle_diameter;
        h.nozzle_flow = ext.nozzle_volume_type.value_or(std::string{});
        // As cmd_INNER_AUTO_REPLENISH_FILAMENT tests it: the feeder can supply the head now, or it
        // finished a load into it.
        h.feeder_can_supply = snap.module_exist && !snap.disable_auto && snap.filament_detected &&
                              snap.sensor_enabled;
        h.loaded_by_feeder = snap.state == "load_finish" || h.feeder_can_supply;
        h.load_failed = snap.state == "load_fail";
        h.record = task_record_locked(i);
        facts.heads.push_back(std::move(h));
    }
    return facts;
}

AmsError AmsBackendSnapmaker::apply_endless_spool_enabled(bool enabled) {
    snapmaker::PrintPreferences changes;
    changes.auto_replenish = enabled;
    return execute_gcode(snapmaker::write_print_preferences_gcode(changes));
}

std::string AmsBackendSnapmaker::end_unload_gcode(bool print_running) const {
    // Before the firmware reports its list, neither the head count nor its support is known.
    const auto prefs = print_preferences();
    if (prefs.end_unload_filament.empty()) {
        return {};
    }
    snapmaker::PrintPreferences changes;
    changes.end_unload_filament = end_unload_list(prefs, soft_heads());
    changes.force = print_running;
    return snapmaker::write_print_preferences_gcode(changes);
}

std::string AmsBackendSnapmaker::standing_print_gcode() const {
    // A running print refuses SET_PRINT_EXTRUDER_MAP and SET_PRINT_USED_EXTRUDERS
    // outright, so only the unload choice can still be applied.
    return end_unload_gcode(/*print_running=*/true);
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
