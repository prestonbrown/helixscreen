// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

#include "ams_backend_cfs.h"

#include "ams_backend_cfs_internal.h"
#include "ams_device_sections.h"
#include "ams_fault_event.h"
#include "cfs_status_parse.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "filament_op_dispatch.h"
#include "filament_variants.h"
#include "firmware_error_envelope.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_error_table.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hv/json.hpp"

namespace helix::printer {

namespace {

/// The exclusive bound of every slot check: the attached unit count, or the 16 names T1A..T4D while
/// total_slots is still 0. That 0 means unknown, not "no bays": the print-start mapping restore can
/// run before the first box frame, and a refusal there loses the mapping for good (#1623).
int slot_index_ceiling(int total_slots) {
    return total_slots > 0 ? total_slots : 16;
}

} // namespace

std::optional<std::pair<std::string, std::string>> CfsErrorDecoder::lookup_message_with_values(
    const std::string& key_code, const nlohmann::json& values, const std::string& fw_msg) {
    const KlipperErrorEntry* found = klipper_error_lookup(key_code);
    if (!found)
        return std::nullopt;
    const KlipperErrorEntry& entry = *found;
    // A preferring entry's table text asserts one cause for a code with
    // several; the firmware's msg says which one actually fired (#1387).
    std::string message = (entry.prefer_fw_msg && !fw_msg.empty()) ? fw_msg : entry.message;
    if (entry.format_values) {
        std::string locator = entry.format_values(values);
        if (!locator.empty()) {
            message += locator;
        }
    }
    return std::make_pair(std::move(message), std::string(entry.hint));
}

std::optional<AmsAlert> CfsErrorDecoder::decode(const std::string& key_code, int unit_index,
                                                int slot_index) {
    const KlipperErrorEntry* found = klipper_error_lookup(key_code);
    if (!found)
        return std::nullopt;

    const KlipperErrorEntry& entry = *found;
    AmsAlert alert;
    alert.message = entry.message;
    alert.hint = entry.hint;
    alert.level = entry.level;
    alert.severity = SlotError::Severity::ERROR;

    // Extract numeric code: "key845" -> "CFS-845"
    if (key_code.size() > 3) {
        alert.error_code = "CFS-" + key_code.substr(3);
    }

    if (entry.level == AmsAlertLevel::UNIT || entry.level == AmsAlertLevel::SLOT) {
        alert.unit_index = unit_index;
    }
    if (entry.level == AmsAlertLevel::SLOT) {
        alert.slot_index = slot_index;
    }

    return alert;
}

nlohmann::json AmsBackendCfs::required_status_objects(const helix::PrinterDiscovery& hw) {
    if (hw.mmu_type() == AmsType::CFS) {
        return helix::json_util::null_object({"box", "motor_control"});
    }
    return nlohmann::json::object();
}

AmsBackendCfs::AmsBackendCfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::CFS;
    system_info_.type_name = "CFS";
    // Converges on the first full box frame (converge_box_bypass_locked()).
    system_info_.supports_bypass = false;
    system_info_.tip_method = TipMethod::CUT;
    system_info_.supports_purge = true;

    // Read from Config, which alone is filled this early: the backend is built before
    // auto-detection runs, so a capability snapshot would route a saved K1 or Hi to the K2 dialect
    // (#968). The Creality Hi speaks the K1's plain BOX_* set. So does the "K2 SE", a K1-family
    // board whose name is_creality_k1() does not match: a printer entry for it must be routed here
    // too (#1278).
    macro_variant_ = (PrinterDetector::is_creality_k1() || PrinterDetector::is_creality_hi())
                         ? CfsMacroVariant::K1
                         : CfsMacroVariant::K2;
    model_macro_variant_ = macro_variant_;

    spdlog::debug("[AMS CFS] Backend created — macro variant: {}",
                  macro_variant_ == CfsMacroVariant::K1 ? "K1 (BOX_*)" : "K2 (CR_BOX_*)");
}

bool AmsBackendCfs::owns_filament_sensor(const std::string& bare_name,
                                         const helix::PrinterDiscovery& discovery) {
    (void)discovery; // CFS owns a single fixed name; no discovery needed.
    return bare_name == "filament_sensor";
}

helix::ams::SkewSupport AmsBackendCfs::skew_support() const {
    // extended_zone_transform is the module that aims a service move where skew correction
    // will land it. api_revision 6 or higher says the box module is a build that goes with it.
    constexpr int kSkewAwareRevision = 6;
    if (!has_extended_zone_transform_ || box_api_revision_.load() < kSkewAwareRevision)
        return {};
    return {helix::ams::SkewSupport::Kind::CorrectsOwnMoves, "", ""};
}

void AmsBackendCfs::on_started() {
    spdlog::debug("[AMS CFS] Backend started — querying initial box state");

    // A start is a new session: the merged stock and flat frames and whether
    // the auto-refill bit has been seen describe the last one.
    stock_box_state_ = nlohmann::json::object();
    flat_box_state_ = nlohmann::json::object();
    box_api_revision_ = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        endless_spool_enable_reported_ = false;
        drop_box_operation_locked();
        bus_reported_empty_ = false;
        tag_readings_.clear();
        // A Klipper restart keeps the last answer until the new one lands; a
        // start has none.
        unit_registration_ = client_ ? UnitRegistration::Unknown : UnitRegistration::None;
    }
    begin_unit_settle();

    open_lane_record_store("cfs");
    watch_print_lifecycle();

    // Query initial state explicitly since the subscription response may have
    // arrived before this backend registered its callback
    query_box_state();
}

void AmsBackendCfs::query_box_state() {
    nlohmann::json objects_to_query = helix::json_util::null_object(
        {"box", "motor_control", "filament_switch_sensor filament_sensor"});
    // Phase synthesis needs target rises to detect purge phase
    objects_to_query["extruder"] = helix::json_util::string_array({"target", "temperature"});

    const nlohmann::json params = helix::json_util::objects_params(std::move(objects_to_query));

    // client_ null in test constructions (CfsRemapHelper passes nullptr).
    if (client_) {
        client_->send_jsonrpc(
            "printer.objects.query", params,
            [this, token = lifetime_.token()](const nlohmann::json& response) {
                const json* status_obj = helix::json_util::find_path(response, "result", "status");
                if (status_obj && status_obj->is_object()) {
                    // Runs on the WebSocket thread; handle_status reads LVGL subjects, so it goes
                    // to main.
                    token.defer("AmsBackendCfs::initial_state", [this, status = *status_obj]() {
                        handle_status(status);
                        spdlog::debug("[AMS CFS] Initial state loaded");
                    });
                } else {
                    spdlog::warn("[AMS CFS] Initial state query returned unexpected format");
                }
            },
            [](const MoonrakerError& err) {
                spdlog::warn("[AMS CFS] Failed to query initial state: {}", err.message);
            });
    }
}

bool AmsBackendCfs::tags_name_spoolman_spools() const {
    return schema_ != CfsSchema::Flat;
}

double AmsBackendCfs::printable_y_shrink_mm() const {
    return cfs_k1_upgrade_y_shrink_mm(PrinterDetector::is_creality_k1());
}

AmsSystemInfo AmsBackendCfs::system_info_locked() const {
    AmsSystemInfo info = system_info_;
    info.operation_steps_revision = box_operation_revision_;
    return info;
}

int AmsBackendCfs::slot_index_bound_locked() const {
    return slot_index_ceiling(system_info_.total_slots);
}

int AmsBackendCfs::bypass_lane_index_locked() const {
    constexpr int kStockExternalLane = 16;
    return macro_variant_ == CfsMacroVariant::Fork ? external_slot_index_ : kStockExternalLane;
}

SlotInfo* AmsBackendCfs::cached_slot_locked(int slot_index) {
    return system_info_.get_slot_global(slot_index);
}

PathSegment AmsBackendCfs::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.filament_loaded ? PathSegment::NOZZLE : PathSegment::NONE;
}

PathSegment AmsBackendCfs::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* slot = system_info_.get_slot_global(slot_index);
    if (!slot) {
        return PathSegment::NONE;
    }

    bool is_active = (system_info_.current_slot == slot_index);

    switch (slot->status) {
    case SlotStatus::AVAILABLE:
    case SlotStatus::FROM_BUFFER:
        if (is_active && system_info_.filament_loaded) {
            return PathSegment::NOZZLE;
        }
        if (is_active && system_info_.action == AmsAction::LOADING) {
            return PathSegment::HUB;
        }
        return PathSegment::HUB;
    case SlotStatus::LOADED:
        // A switch that reads empty says the strand is not there yet; one that never reported
        // leaves the box's word.
        return filament_sensor_seen_ && !last_filament_detected_ ? PathSegment::OUTPUT
                                                                 : PathSegment::NOZZLE;
    default:
        return PathSegment::NONE;
    }
}

PathSegment AmsBackendCfs::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& alert : system_info_.alerts) {
        if (alert.level == AmsAlertLevel::SLOT) {
            return PathSegment::LANE;
        }
        if (alert.level == AmsAlertLevel::SYSTEM || alert.level == AmsAlertLevel::UNIT) {
            return PathSegment::HUB;
        }
    }
    return PathSegment::NONE;
}

bool AmsBackendCfs::box_runout_needs_notice(int prev_useup, int useup, bool job_running,
                                            bool toolhead_has_filament) {
    // filament_useup is a sticky latch that reads 1 on an idle machine, so only
    // a fresh 0 -> 1 edge is a runout; the first reading (-1) is not.
    return prev_useup == 0 && useup == 1 && job_running && toolhead_has_filament;
}

void AmsBackendCfs::refresh_translated_texts() {
    AmsEngineBackend::refresh_translated_texts();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!phase_fault_stands_locked()) {
        return;
    }
    phase_fault_text_ = phase_verdict_message(phase_fault_, phase_fault_spool_used_up_);
    job_.reword_failure(phase_fault_text_);
    system_info_.operation_detail = phase_fault_text_;
}

bool AmsBackendCfs::can_clear_unaccounted_toolhead() const {
    return AmsBackend::can_clear_unaccounted_toolhead() &&
           macro_variant_ != CfsMacroVariant::Fork && flat_schema_verified();
}

int AmsBackendCfs::unaccounted_toolhead_clear_slot() const {
    return helix::ui::kExternalSpoolSlot;
}

std::optional<bool> AmsBackendCfs::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // null until the first reading, and forever on a printer without the switch.
    if (!filament_sensor_seen_) {
        return std::nullopt;
    }
    return last_filament_detected_ && system_info_.current_slot < 0;
}

std::optional<helix::ErrorEvent> AmsBackendCfs::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.action != AmsAction::ERROR || system_info_.operation_detail.empty()) {
        return std::nullopt;
    }
    // Only Reset CFS: it moves nothing and works cold, and there is usually no print to resume. The
    // firmware's BOX_TNN_RETRY_PROCESS may resume a paused print, so it is not offered.
    std::vector<helix::RecoveryAction> actions;
    if (const std::string clear = reset_gcode(macro_variant_); !clear.empty()) {
        actions.push_back({lv_tr("Reset CFS"), clear, "cfs::error_clear", "danger"});
    }
    std::string detail = lv_tr(system_info_.operation_detail.c_str());
    if (actions.empty()) {
        // No command clears the box's error: say what does.
        detail += "\n\n";
        detail += lv_tr("Fix the cause, then run the command again. A Klipper restart also clears "
                        "the error.");
    }
    return helix::make_ams_fault_event(helix::ErrorSource::CFS, lv_tr("Filament operation failed"),
                                       std::move(detail), std::move(actions));
}

bool AmsBackendCfs::job_end_clears_box_error(PrintState prev, PrintState now,
                                             bool box_fault_reported) {
    return box_fault_reported && job_holds_machine(prev) && !job_holds_machine(now);
}

bool AmsBackendCfs::is_box_fault_line(const std::string& raw_line) {
    if (!helix::is_bang_line(raw_line))
        return false;
    const auto env = helix::find_firmware_error_envelope(raw_line);
    return env && env->scheme == helix::FirmwareCodeScheme::ErrorTable &&
           helix::printer::is_box_fault_code(env->code);
}

void AmsBackendCfs::watch_print_lifecycle() {
    if (!api_ || !lv_is_initialized())
        return;
    auto& print = api_->printer_state().print_state();
    lv_subject_t* lifecycle = print.get_print_lifecycle_subject();
    // A backend started ahead of PrinterState's subjects has no lifecycle to watch.
    if (!helix::subject_is_live(lifecycle))
        return;
    last_lifecycle_ = print.get_print_lifecycle();
    print_lifecycle_observer_ = helix::ui::observe_print_lifecycle(
        lifecycle, this,
        [](AmsBackendCfs* self, PrintState now) { self->on_print_lifecycle_changed(now); },
        print.get_static_subjects_lifetime());
}

void AmsBackendCfs::on_print_lifecycle_changed(PrintState now) {
    const PrintState prev = last_lifecycle_;
    last_lifecycle_ = now;
    if (!job_holds_machine(now)) {
        tube_runout_warned_.clear();
    }
    if (!job_end_clears_box_error(prev, now, box_fault_reported_))
        return;
    const std::string clear = reset_gcode(macro_variant_);
    if (clear.empty())
        return;
    box_fault_reported_ = false;
    spdlog::info("{} Job ended after a box fault; clearing the latched box error",
                 backend_log_tag());
    execute_gcode(clear);
}

std::vector<helix::RecoveryAction> AmsBackendCfs::build_recovery_actions() const {
    // Caller holds mutex_.
    std::vector<helix::RecoveryAction> actions;

    // RESUME, not BOX_ERROR_RESUME_PROCESS: that one leaves the job paused, and RESUME runs it. The
    // next move extrudes, so the nozzle must be hot, and by now it has usually cooled.
    actions.push_back({lv_tr("Resume"), "RESUME", "cfs::resume", "primary",
                       /*needs_hot_nozzle=*/true});

    // For a box that latched an error or was disabled, where RESUME does nothing. Moves no
    // filament, so it works cold.
    if (const std::string clear = reset_gcode(macro_variant_); !clear.empty()) {
        actions.push_back({lv_tr("Reset CFS"), clear, "cfs::error_clear", "danger"});
    }
    return actions;
}

/// The global bay a box.py line names as "Box <n>, slot <m>" (both 1-based,
/// any case, like the matches that call it), or nullopt when the line names none.
static std::optional<int> flat_box_slot_named(std::string_view line) {
    const std::string lowered = helix::text_io::to_lower(line);
    const size_t at = lowered.find("box ");
    if (at == std::string::npos) {
        return std::nullopt;
    }
    std::string_view rest = std::string_view(lowered).substr(at + 4);
    const auto box = helix::text_io::scan_number<int>(rest);
    if (!box || rest.substr(0, 7) != ", slot ") {
        return std::nullopt;
    }
    rest.remove_prefix(7);
    const auto slot = helix::text_io::scan_number<int>(rest);
    if (!slot || *box < 1 || *slot < 1 || *slot > kBaysPerBox) {
        return std::nullopt;
    }
    return (*box - 1) * kBaysPerBox + (*slot - 1);
}

/// box.py's own runout as its status shows it: the clog detector stands down
/// (state "disabled" while enabled) and the tube's leftover may be counted.
static bool flat_runout_open(const nlohmann::json& state) {
    if (const auto* path = helix::json_util::find_object(state, "load_path")) {
        if (const auto* det = helix::json_util::find_object(*path, "clog_detection")) {
            if (helix::json_util::safe_bool(*det, "enabled", false) &&
                helix::json_util::safe_string(*det, "state") == "disabled") {
                return true;
            }
        }
    }
    const auto* runout = helix::json_util::find_object(state, "runout");
    return runout != nullptr &&
           helix::json_util::read_field<double>(*runout, "leftover_mm").has_value();
}

/// The bay box.py is feeding the print from, or nullopt while it tracks none.
static std::optional<int> flat_tracked_slot(const nlohmann::json& state) {
    const auto* path = helix::json_util::find_object(state, "load_path");
    if (path == nullptr || !helix::json_util::safe_bool(*path, "tracking_active", false)) {
        return std::nullopt;
    }
    const auto slot = helix::json_util::read_field<int>(*path, "source_slot");
    if (!slot || *slot < 0) {
        return std::nullopt;
    }
    return slot;
}

void AmsBackendCfs::watch_flat_runout_episode(const nlohmann::json& state) {
    const bool open = flat_runout_open(state);
    const bool was_open = std::exchange(flat_runout_open_, open);
    if (open || !was_open) {
        return;
    }
    // A runout box.py closes without tracking the bay any more is a tail that
    // ran out or became the external spool: the warning still holds.
    const auto slot = flat_tracked_slot(state);
    if (!slot) {
        return;
    }
    if (tube_runout_warned_.erase(*slot) == 0) {
        return;
    }
    const std::string label = helix::ui::lane_label(lane_noun(), *slot);
    spdlog::info("{} runout on {} cleared with the bay still feeding; clog detection resumes",
                 backend_log_tag(), label);
    helix::Notice notice{
        helix::NoticeSeverity::INFO,
        fmt::format(
            fmt::runtime(lv_tr("The CFS runout on {} cleared. Printing continues normally.")),
            label)};
    notice.keep_in_history = true;
    helix::publish_notice(notice);
}

std::optional<helix::ErrorEvent>
AmsBackendCfs::classify_error(const std::string& raw_line,
                              const helix::ClassifyContext& ctx) const {
    // The generic classifier decodes every key8xx code. The messages below come on the plain
    // response channel.
    if (helix::is_bang_line(raw_line)) {
        // A mark too many costs one BOX_ERROR_CLEAR at the end of the job.
        if (is_box_fault_line(raw_line)) {
            box_fault_reported_ = true;
        }
        if (raw_line.find("[BOX]") != std::string::npos) {
            box_error_lines_.fetch_add(1, std::memory_order_relaxed);
        }
        return std::nullopt;
    }

    // box.py prints on from the tube when a slot runs dry and says so only on the console: "[BOX]:
    // Box 1, slot 2 ran out. The print carries on with the filament left in the tube." A notice,
    // since the router shows every event as an error, and the line still reaches every other
    // reader.
    const std::string_view text = helix::strip_respond_info_prefix(raw_line);
    // motor_control.py's CALIBRATE_CUT_POS, from our routine or a console:
    // "Cut calibration saved cut_pos_x=-8.7000".
    if (text.rfind("Cut calibration saved cut_pos_x=", 0) == 0) {
        cut_position_saved_.store(true, std::memory_order_relaxed);
    }
    if (helix::text_io::contains_ignore_case(text, "Loading Box ")) {
        if (const auto loaded = flat_box_slot_named(text)) {
            tube_runout_warned_.erase(*loaded);
        }
    }
    if (ctx.is_printing && !ctx.is_paused) {
        if (helix::text_io::contains_ignore_case(text, "ran out") &&
            helix::text_io::contains_ignore_case(text, "carries on")) {
            const auto bay = flat_box_slot_named(text);
            // box.py repeats the line while the tube runs down: one warning a runout.
            if (!tube_runout_warned_.insert(bay.value_or(-1)).second) {
                return std::nullopt;
            }
            const std::string label = bay ? helix::ui::lane_label(lane_noun(), *bay) : "";
            spdlog::info("{} box ran out on {} mid-job; printing from the tube", backend_log_tag(),
                         label.empty() ? "?" : label);
            helix::Notice notice{
                helix::NoticeSeverity::WARNING,
                label.empty() ? std::string(lv_tr("The CFS ran out of filament. Printing "
                                                  "continues on what is left in the tube."))
                              : fmt::format(fmt::runtime(lv_tr("The CFS ran out of filament in {}. "
                                                               "Printing continues on what is left "
                                                               "in the tube.")),
                                            label),
                10000};
            notice.keep_in_history = true;
            helix::publish_notice(notice);
            return std::nullopt;
        }
    }

    // The box says this only from its runout handler, which Klipper runs after PAUSE. So the same
    // words typed into the console of an idle printer raise nothing.
    if (!ctx.is_paused) {
        return std::nullopt;
    }

    // Klipper's respond_info() emits "// <text>". Strip it for display; match on
    // the remainder so a firmware that drops the prefix still hits.
    std::string detail(helix::strip_respond_info_prefix(raw_line));

    // Fragments rather than whole sentences, so a reworded message still matches. All four literals
    // are from box_wrapper in the K1's V2.3.5.34 image.
    const bool no_matching_spool = helix::text_io::contains_ignore_case(detail, "identical suppl");
    // "no auto refill" shares no fragment with "disable material automatic refill".
    const bool refill_disabled =
        (helix::text_io::contains_ignore_case(detail, "automatic refill") &&
         helix::text_io::contains_ignore_case(detail, "disab")) ||
        helix::text_io::contains_ignore_case(detail, "no auto refill");
    // The slot has a matching group, but no member of it reports material: another cause than
    // no_matching_spool, with another fix.
    const bool no_tray_available =
        helix::text_io::contains_ignore_case(detail, "tray with ingredient");

    std::lock_guard<std::mutex> lock(mutex_);

    // For a wording none of these match: a line about refilling, on a paused job, with no filament
    // at the gate. Weaker evidence, so it shows the firmware's own words.
    const bool weak_refill_hint = !no_matching_spool && !refill_disabled && !no_tray_available &&
                                  helix::text_io::contains_ignore_case(detail, "refill") &&
                                  system_info_.filament_runout;

    if (!no_matching_spool && !refill_disabled && !no_tray_available && !weak_refill_hint) {
        return std::nullopt;
    }

    std::string message;
    if (no_matching_spool) {
        message = lv_tr("Filament ran out and the CFS found no matching spool to switch to. "
                        "Load a spool of the same material and color, then resume.");
    } else if (refill_disabled) {
        message = lv_tr("Filament ran out. Auto-Refill is off, so the CFS will not switch "
                        "spools on its own. Load filament, then resume.");
    } else if (no_tray_available) {
        message = lv_tr("Filament ran out. The CFS knows which spools match, but those slots "
                        "are empty. Load one of them, then resume.");
    } else {
        message = detail;
    }

    const char* reason = no_matching_spool   ? "no matching spool"
                         : refill_disabled   ? "auto-refill off"
                         : no_tray_available ? "matching slots empty"
                                             : "unrecognized wording";
    spdlog::warn("{} Runout: CFS declined to auto-refill ({}): {}", backend_log_tag(), reason,
                 detail);

    helix::ErrorEvent e = helix::make_ams_fault_event(
        helix::ErrorSource::CFS, lv_tr("Filament Runout"), message, build_recovery_actions());
    // The untranslated line, by which the router recognizes the same fault on another channel.
    e.raw_detail = detail;
    return e;
}

helix::printer::EndlessSpoolCapabilities AmsBackendCfs::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    // Until a frame states the bit, Off would be a guess. A unit being up does not mean it came.
    if (!endless_spool_enable_reported_) {
        return {.availability = EndlessSpoolAvailability::Available,
                .enabled = EndlessSpoolEnabled::Unknown,
                .editability = EndlessSpoolEditability::ReadOnly,
                .restriction = EndlessSpoolRestriction::NotReady};
    }

    // The box swaps only between identical spools, so with every group a single lane a runout stops
    // the print (#1391). A frame that never stated the groups proves nothing.
    EndlessSpoolEnabled enabled =
        system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off;
    // A flat module's swap plan covers the loaded spool alone.
    const bool loaded_only = flat_backup_edges_.has_value();
    // The fork's swap plan answers the same question for the loaded spool: an
    // empty chain means a runout now has nothing to swap to.
    const auto& edges = flat_backup_edges_;
    if (enabled == EndlessSpoolEnabled::On &&
        ((system_info_.endless_spool_groups_reported &&
          endless_spool_config_from_groups(system_info_.endless_spool_group_ids).empty()) ||
         (edges && endless_spool_config_from_edges(*edges).empty()))) {
        enabled = EndlessSpoolEnabled::OnWithoutBackup;
    }

    // The box takes an explicit on/off, except a flat module with no verified
    // dialect, where reject_if_flat_schema() refuses the setter.
    const bool switchable = flat_schema_verified();
    return {.availability = EndlessSpoolAvailability::Available,
            .enabled = enabled,
            .editability = EndlessSpoolEditability::ReadOnly,
            .restriction = EndlessSpoolRestriction::FirmwareManaged,
            .switchable = switchable,
            .backup_loaded_only = loaded_only};
}

AmsError AmsBackendCfs::apply_endless_spool_enabled(bool enabled) {
    if (auto err = reject_if_flat_schema("Endless Spool"); !err.success()) {
        return err;
    }
    // A setter: the handler reads ENABLE, and Creality's own master-server always sends it.
    const std::string setter = macro_variant_ == CfsMacroVariant::Fork
                                   ? "_BOX_SET_RUNOUT_SWAP ENABLE="
                                   : "BOX_ENABLE_AUTO_REFILL ENABLE=";
    // A send that ran, not one that went out: some dialects lack the command.
    return send_endless_spool_switch(setter + (enabled ? "1" : "0"),
                                     [this, enabled]() { record_auto_refill_sent(enabled); });
}

helix::printer::EndlessSpoolConfig AmsBackendCfs::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A plan published while swapping is off backs nothing up.
    if (!system_info_.endless_spool_enabled || !flat_backup_edges_) {
        return {};
    }
    return endless_spool_config_from_edges(*flat_backup_edges_);
}

std::optional<int> AmsBackendCfs::runout_backup_for(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!system_info_.endless_spool_enabled || slot < 0) {
        return -1;
    }
    if (flat_backup_edges_) {
        return endless_spool_backup_for(endless_spool_config_from_edges(*flat_backup_edges_), slot);
    }
    if (!system_info_.endless_spool_groups_reported) {
        return std::nullopt;
    }
    // The box refills from a same_material-identical spool that is in its
    // slot: the first other loaded member of this slot's group.
    const auto& ids = system_info_.endless_spool_group_ids;
    if (static_cast<size_t>(slot) >= ids.size() || ids[static_cast<size_t>(slot)] < 0) {
        return -1;
    }
    const int group = ids[static_cast<size_t>(slot)];
    for (int other = 0; other < static_cast<int>(ids.size()); ++other) {
        if (other == slot || ids[static_cast<size_t>(other)] != group) {
            continue;
        }
        const SlotInfo* info = system_info_.get_slot_global(other);
        if (info && slot_status_reports_filament(info->status).value_or(false)) {
            return other;
        }
    }
    return -1;
}

bool AmsBackendCfs::firmware_lacks_slot_material(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (schema_ == CfsSchema::Flat || bays_without_material_.count(slot) == 0) {
        return false;
    }
    const auto record = helix::ams::lane_sources(lane_id(slot)).record;
    if (!record || !record->material || record->material->empty()) {
        return false;
    }
    // No code at all, a recycled base included, so no write will label the bay.
    return material_code_locked(*record->material, record->brand.value_or(std::string{}),
                                record->catalog_id.value_or(std::string{}))
        .empty();
}

void AmsBackendCfs::record_auto_refill_sent(bool enable) {
    // The box resends the bit only when it changes, so it never confirms a value it already held.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.endless_spool_enabled = enable;
        endless_spool_enable_reported_ = true;
    }
    emit_event(EVENT_STATE_CHANGED);
}

bool AmsBackendCfs::reports_firmware_tool_mapping() const {
    // A K1's status has no `map`, so waiting for one would strand a restore (#1270). The command
    // itself works there.
    return macro_variant_ != CfsMacroVariant::K1;
}

uint64_t AmsBackendCfs::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return firmware_map_generation_;
}

std::vector<helix::printer::DeviceSection> AmsBackendCfs::get_device_sections() const {
    using helix::printer::device_section;
    // Described by what the section holds on this firmware: Refresh RFID and
    // the link test are each offered only where the firmware supports them.
    std::vector<helix::printer::DeviceSection> sections = {
        device_section("maintenance", 0,
                       offers_rfid_refresh()    ? TR_NOOP("RFID and nozzle care")
                       : fork_box_links_.load() ? TR_NOOP("Nozzle and link care")
                                                : TR_NOOP("Nozzle care")),
    };
    if (macro_variant_ == CfsMacroVariant::K1) {
        sections.push_back(
            device_section("calibration", 1, TR_NOOP("Cutter and purge chute calibration")));
    } else {
        // Titled for the buttons that follow, which gate on the same two answers.
        const bool belts = can_tension_belts();
        const bool cutter = !cutter_calibration_gcode().empty();
        if (belts || cutter) {
            sections.push_back(device_section("calibration", 1,
                                              belts && cutter
                                                  ? TR_NOOP("Belt tension and cutter calibration")
                                              : belts ? TR_NOOP("Belt tension")
                                                      : TR_NOOP("Cutter position")));
        }
    }
    return sections;
}

std::vector<helix::printer::DeviceAction> AmsBackendCfs::get_device_actions() const {
    using DA = helix::printer::DeviceAction;
    std::vector<DA> actions;
    if (offers_rfid_refresh()) {
        actions.push_back(DA::button("refresh_rfid", "Refresh RFID", "maintenance", "",
                                     "Re-read spool RFID tags and remaining length"));
    }
    actions.push_back(DA::button("nozzle_clean", "Clean Nozzle", "maintenance", "",
                                 "Wipe nozzle on silicone cleaning strip")
                          .with_machine_motion());
    // Only the Fork's boxes[] says whether each box answered.
    if (fork_box_links_.load()) {
        actions.push_back(DA::button("comm_test", "Communication Test", "maintenance", "",
                                     "Test RS-485 link to CFS units"));
    }
    // Every calibration action moves the toolhead (the cutter and chute home it,
    // the K2 belt macro may), and only one calibration may run at a time.
    std::vector<DA> calibration;
    if (can_tension_belts()) {
        DA belts = DA::button("tension_belts", "Tension Belts", "calibration", "",
                              "Set the X and Y belts with the motorized tensioners")
                       .with_machine_motion();
        belts.guided_flow = "cfs_belt_tension";
        calibration.push_back(std::move(belts));
    }
    if (!cutter_calibration_gcode().empty()) {
        DA cutter = DA::button("calibrate_cutter", "Calibrate Cutter", "calibration", "",
                               "Home and sweep the cutter to re-find its position")
                        .with_machine_motion();
        cutter.guided_flow = "cfs_cutter";
        calibration.push_back(std::move(cutter));
    }
    if (macro_variant_ == CfsMacroVariant::K1) {
        DA chute = DA::button("calibrate_purge_chute", "Calibrate Purge Chute", "calibration", "",
                              "Guide the toolhead to the chute's extrude position")
                       .with_machine_motion();
        chute.guided_flow = "cfs_purge_chute";
        calibration.push_back(std::move(chute));
    }
    for (DA& a : calibration) {
        if (calibration_in_flight_) {
            a.enabled = false;
            a.disable_reason = TR_NOOP("Calibration in progress");
        }
        actions.push_back(std::move(a));
    }
    return actions;
}

AmsError AmsBackendCfs::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    if (action_id == "refresh_rfid") {
        // Reads every connected unit's tags, which an insert does not (#1077). ADDR is the 1-based
        // unit, NUM a bit per bay.
        std::vector<int> unit_addrs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& unit : system_info_.units) {
                if (unit.connected) {
                    unit_addrs.push_back(unit.unit_index + 1);
                }
            }
        }
        for (int addr : unit_addrs) {
            execute_gcode("BOX_INFO_REFRESH ADDR=" + std::to_string(addr) + " NUM=15");
        }
        // Re-query box state so the freshly-probed RFID/length values land in the
        // UI. The box module publishes the updated `box` object after the scan.
        query_box_state();
        return AmsErrorHelper::success();
    }

    if (action_id == "nozzle_clean") {
        return execute_gcode(macro_variant_ == CfsMacroVariant::Fork ? "NOZZLE_CLEAN"
                                                                     : "BOX_NOZZLE_CLEAN");
    }

    if (action_id == "comm_test") {
        return do_run_device_action(action_id, value, nullptr);
    }

    if (action_id == "calibrate_cutter") {
        return calibrate_cutter();
    }

    if (action_id == "tension_belts") {
        return tension_belts();
    }

    if (action_id == "calibrate_purge_chute") {
        // The overlay opens the guided flow instead of running this.
        return AmsErrorHelper::not_supported(
            "Purge chute calibration runs through the guided overlay");
    }

    return AmsErrorHelper::not_supported("Unknown action: " + action_id);
}

AmsError AmsBackendCfs::do_run_device_action(const std::string& action_id, const std::any& value,
                                             DeviceActionDone on_done) {
    if (action_id != "comm_test") {
        return AmsSubscriptionBackend::do_run_device_action(action_id, value, std::move(on_done));
    }
    if (!fork_box_links_.load()) {
        return AmsErrorHelper::not_supported("Communication test");
    }
    if (!client_) {
        return AmsErrorHelper::not_connected();
    }
    // A fresh read rather than the merged state: the answer must come from the
    // printer now, and no answer at all is a result of its own.
    const nlohmann::json params =
        helix::json_util::objects_params(helix::json_util::null_object({"box"}));
    auto done = std::make_shared<DeviceActionDone>(std::move(on_done));
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [token, done](const nlohmann::json& response) {
            const nlohmann::json* box =
                helix::json_util::find_path(response, "result", "status", "box");
            // The verdict translates its text, which only the main thread may do.
            token.defer("AmsBackendCfs::comm_test",
                        [done, box = box != nullptr ? *box : nlohmann::json()]() {
                            const AmsError verdict =
                                !box.is_null() ? comm_test_verdict(box)
                                               : AmsError(AmsResult::TIMEOUT, "Reply without box",
                                                          lv_tr("No answer from the CFS"),
                                                          lv_tr("The printer replied without CFS "
                                                                "status. Check that Klipper is "
                                                                "running."));
                            spdlog::info("[AMS CFS] Communication test: {} {}", verdict.user_msg,
                                         verdict.technical_msg);
                            if (*done) {
                                (*done)(verdict);
                            }
                        });
        },
        [token, done](const MoonrakerError& err) {
            token.defer("AmsBackendCfs::comm_test_failed", [done, message = err.message]() {
                const AmsError verdict(
                    AmsResult::TIMEOUT, "Communication test query failed: " + message,
                    lv_tr("No answer from the CFS"),
                    lv_tr("The printer did not reply. Check that Klipper is running."));
                spdlog::warn("[AMS CFS] {}", verdict.technical_msg);
                if (*done) {
                    (*done)(verdict);
                }
            });
        },
        kCommTestTimeoutMs, /*silent=*/true);
    return AmsErrorHelper::success();
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
