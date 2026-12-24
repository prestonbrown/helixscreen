// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_ring_runner.h"

#include "ui_modal.h"
#include "ui_panel_print_select.h"
#include "ui_print_start_controller.h"
#include "ui_temperature_utils.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_plate_context.h"
#include "calibration_history_store.h"
#include "core/data_root_resolver.h"
#include "core/http_executor.h"
#include "core/observer_factory.h"
#include "filament_database.h"
#include "filament_op_heater.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "locale_formats.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "nozzle_size.h"
#include "pa_tower_start.h"
#include "panel_widget_manager.h"
#include "preset_materials.h"
#include "print_area.h"
#include "print_job_state.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "skew_ring_print.h"
#include "tool_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <utility>

#include "hv/json.hpp"

namespace helix::ui {

using nlohmann::json;
using skew_ring::Another;
using skew_ring::ReadingCheck;
using skew_ring::Side;

namespace {

constexpr const char* kLogTag = "[SkewRing]";
constexpr int kStoreVersion = 1;
/// A wall offset under this is not worth a line.
constexpr double kWallsMatterMm = 0.05;
/// A skew past this (0.5 mm per 100 mm) is a frame out of square: correction can be saved,
/// but the gantry is what needs it.
constexpr double kSquareGantrySkew = 0.005;
/// "No skew found" is said only when the readings could have shown one this small.
constexpr double kNoSkewMaxError = 0.0005;
/// How far a configured filament may be from 1.75 mm and still print the ring.
constexpr float kDiameterToleranceMm = 0.1f;
/// The config holds a skew to six decimals.
constexpr double kSameSkew = 1e-6;

json record_to_json(const std::optional<SkewRingRecord>& r) {
    if (!r) {
        return nullptr;
    }
    return {{"material", r->material},
            {"time", static_cast<int64_t>(r->time)},
            {"session", r->session.to_json()}};
}

std::optional<SkewRingRecord> record_from_json(const json& doc, const char* key) {
    const json* object = json_util::find_object(doc, key);
    if (!object) {
        return std::nullopt;
    }
    const json* stored = json_util::find_member(*object, "session");
    auto session = stored ? skew_ring::Session::from_json(*stored) : std::nullopt;
    if (!session) {
        return std::nullopt;
    }
    return SkewRingRecord{json_util::safe_string(*object, "material"),
                          static_cast<std::time_t>(json_util::safe_int64(*object, "time")),
                          std::move(*session)};
}

bool has_readings(const skew_ring::Session& session) {
    return !session.readings().empty() || session.reached() > 0;
}

std::string date_text(std::time_t t) {
    const std::tm* local = std::localtime(&t);
    return local ? locale::format_localized_month_day(local) : std::string();
}

std::string readings_text(const std::vector<double>& readings) {
    std::string text;
    for (const double mm : readings) {
        text += fmt::format("{}{:.2f}", text.empty() ? "" : "   ", mm);
    }
    return text;
}

const char* spot_name(skew_ring::Direction direction, Side side) {
    static constexpr const char* kNames[skew_ring::kSides][skew_ring::kDirections] = {
        {TR_NOOP("One dot, outside"), TR_NOOP("Two dots, outside"), TR_NOOP("Three dots, outside"),
         TR_NOOP("Four dots, outside")},
        {TR_NOOP("One dot, inside"), TR_NOOP("Two dots, inside"), TR_NOOP("Three dots, inside"),
         TR_NOOP("Four dots, inside")}};
    return lv_tr(kNames[static_cast<size_t>(side)][static_cast<size_t>(direction)]);
}

const char* odd_walls_text(skew_ring::Direction direction) {
    static constexpr const char* kTexts[skew_ring::kDirections] = {
        TR_NOOP("One dot does not match the others. Check there for a string or a blob, then "
                "measure it again, outside and inside."),
        TR_NOOP("Two dots do not match the others. Check there for a string or a blob, then "
                "measure them again, outside and inside."),
        TR_NOOP("Three dots do not match the others. Check there for a string or a blob, then "
                "measure them again, outside and inside."),
        TR_NOOP("Four dots do not match the others. Check there for a string or a blob, then "
                "measure them again, outside and inside.")};
    return lv_tr(kTexts[static_cast<size_t>(direction)]);
}

/// What a lane's filament prints at: its own values, else its material's. nullopt when
/// neither says, as for a lane with no material set.
std::optional<presets::SlotTemps> lane_temps(const SlotInfo& info) {
    presets::SlotTemps temps{info.nozzle_print_temp(), info.bed_temp};
    if (const auto material = filament::find_material(info.material)) {
        temps.nozzle = temps.nozzle > 0 ? temps.nozzle : material->nozzle_recommended();
        temps.bed = temps.bed > 0 ? temps.bed : material->bed_temp;
    }
    return temps.nozzle > 0 && temps.bed > 0 ? std::optional(temps) : std::nullopt;
}

std::optional<helix::AvailableSlot> find_lane(const std::vector<helix::AvailableSlot>& slots,
                                              std::optional<int> slot) {
    const auto it = std::find_if(slots.begin(), slots.end(),
                                 [slot](const auto& s) { return slot && s.slot_index == *slot; });
    return it == slots.end() ? std::nullopt : std::optional(*it);
}

const char* refusal_message(SkewRingRefusal refusal) {
    switch (refusal) {
    case SkewRingRefusal::Ok:
        break;
    case SkewRingRefusal::NoRing:
        return lv_tr("No ring fits this bed.");
    case SkewRingRefusal::NoToolpath:
        return lv_tr("The ring prints with 0.4 and 0.6 mm nozzles only.");
    case SkewRingRefusal::Filament:
        return lv_tr("The ring is made for 1.75 mm filament.");
    case SkewRingRefusal::JobHoldsMachine:
        return lv_tr("A print holds the printer.");
    case SkewRingRefusal::NotReady:
        return lv_tr("The printer is not ready.");
    }
    return "";
}

} // namespace

std::string skew_ring_reading_refusal(ReadingCheck check, int ring_mm, Side side,
                                      double reading_mm) {
    switch (check) {
    case ReadingCheck::Ok:
        return {};
    case ReadingCheck::Inches:
        return lv_tr("That looks like inches. Set the caliper to mm.");
    case ReadingCheck::OtherJaws:
        return side == Side::Outside ? lv_tr("That is an inside size. Use the outside jaws.")
                                     : lv_tr("That is an outside size. Use the inside jaws.");
    case ReadingCheck::OtherRing:
        for (const int ring : skew_ring::kRingSizesMm) {
            if (ring != ring_mm && skew_ring::plausible(ring, side, reading_mm)) {
                return fmt::format(
                    fmt::runtime(lv_tr("That fits the {} mm ring. Check which ring you have.")),
                    ring);
            }
        }
        break;
    case ReadingCheck::Implausible:
        break;
    }
    return fmt::format(
        fmt::runtime(lv_tr("Not close to {:.0f} mm. Check it and zero the caliper.")),
        skew_ring::nominal_mm(ring_mm, side));
}

SkewRingWords skew_ring_words(const skew_ring::Result& result, bool uneven) {
    SkewRingWords w;
    const double per_100 = result.skew * 100.0;
    w.skew = fmt::format(fmt::runtime(lv_tr("{:.2f} mm per 100 mm")), std::fabs(per_100));
    const bool established = !uneven && skew_ring::skew_established(result);
    if (established) {
        w.skew_detail = result.skew > 0 ? lv_tr("The back leans to the right.")
                                        : lv_tr("The back leans to the left.");
    } else if (!uneven && std::fabs(result.skew) <= result.skew_error &&
               result.skew_error < kNoSkewMaxError) {
        w.skew_detail = lv_tr("No skew found.");
    } else if (!uneven && std::fabs(result.skew) <= 2.0 * result.skew_error) {
        w.skew_detail = fmt::format(
            fmt::runtime(lv_tr("±{:.2f} mm. Too small to tell from the measuring error.")),
            result.skew_error * 100.0);
    } else {
        w.skew_detail = lv_tr("Cannot tell from these readings.");
    }
    const std::string percent = fmt::format("{:.2f}%", result.scale() * 100.0);
    w.size = percent;
    w.size_detail = fmt::format(fmt::runtime(lv_tr("OrcaSlicer filament shrinkage: {}")), percent);
    if (std::fabs(result.wall_offset_mm) > kWallsMatterMm) {
        w.walls = fmt::format("{:.2f} mm", std::fabs(result.wall_offset_mm));
        w.walls_detail = result.wall_offset_mm > 0 ? lv_tr("Outsides print large, insides small.")
                                                   : lv_tr("Outsides print small, insides large.");
    }
    if (uneven) {
        w.note = lv_tr("The print is uneven, so treat these numbers as rough.");
    } else if (established && std::fabs(result.skew) > kSquareGantrySkew) {
        w.note = lv_tr("This is a lot of skew. Square the gantry first, then measure again.");
    }
    return w;
}

SkewRingRunner* get_skew_ring_runner() {
    return PanelWidgetManager::instance().shared_resource<SkewRingRunner>();
}

SkewRingRunner::SkewRingRunner(PrinterState& state)
    : state_(state), on_printed_([]() { return_to_skew_ring_overlay(); }),
      save_(state, [this]() { publish(); }) {}

SkewRingRunner::~SkewRingRunner() {
    lifetime_.invalidate();
    print_state_observer_.reset();
    bed_observer_.reset();
    lanes_observer_.reset();
    if (subjects_initialized_) {
        subjects_initialized_ = false;
        subjects_.deinit_all();
    }
}

void SkewRingRunner::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(stage_subject_, 0, "skew_ring_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(refusal_, 0, "skew_ring_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(preset_subject_, 0, "skew_ring_preset", subjects_);
    UI_MANAGED_SUBJECT_INT(has_lanes_, 0, "skew_ring_has_lanes", subjects_);
    UI_MANAGED_SUBJECT_INT(has_marks_lanes_, 0, "skew_ring_has_marks_lanes", subjects_);
    UI_MANAGED_SUBJECT_INT(has_marks_, 0, "skew_ring_has_marks", subjects_);
    UI_MANAGED_SUBJECT_INT(lane_color_, 0, "skew_ring_lane_color", subjects_);
    UI_MANAGED_SUBJECT_INT(marks_color_, 0, "skew_ring_marks_color", subjects_);
    UI_MANAGED_SUBJECT_INT(has_session_, 0, "skew_ring_has_session", subjects_);
    UI_MANAGED_SUBJECT_INT(has_last_, 0, "skew_ring_has_last", subjects_);
    UI_MANAGED_SUBJECT_INT(has_error_, 0, "skew_ring_has_error", subjects_);
    UI_MANAGED_SUBJECT_INT(choosing_subject_, 0, "skew_ring_choosing", subjects_);
    UI_MANAGED_SUBJECT_INT(direction_, -1, "skew_ring_direction", subjects_);
    UI_MANAGED_SUBJECT_INT(side_, 0, "skew_ring_side", subjects_);
    UI_MANAGED_SUBJECT_INT(ring_subject_, skew_ring::kRingSizesMm[0], "skew_ring_mm", subjects_);
    UI_MANAGED_SUBJECT_INT(has_walls_, 0, "skew_ring_has_walls", subjects_);
    UI_MANAGED_SUBJECT_INT(has_note_, 0, "skew_ring_has_note", subjects_);
    UI_MANAGED_SUBJECT_INT(has_message_, 0, "skew_ring_has_message", subjects_);
    UI_MANAGED_SUBJECT_INT(result_saved_, 0, "skew_ring_result_saved", subjects_);
    UI_MANAGED_SUBJECT_INT(slot_, 0, "skew_ring_slot", subjects_);
    UI_MANAGED_SUBJECT_INT(slots_, static_cast<int>(skew_ring::kReadingsWanted), "skew_ring_slots",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(back_hidden_, 0, "skew_ring_back_hidden", subjects_);
    UI_MANAGED_SUBJECT_INT(skip_hidden_, 1, "skew_ring_skip_hidden", subjects_);
    UI_MANAGED_SUBJECT_INT(primary_hidden_, 1, "skew_ring_primary_hidden", subjects_);
#define SKEW_RING_TEXT(member, name)                                                               \
    UI_MANAGED_SUBJECT_STRING(member.subject, member.buf, "", name, subjects_)
    SKEW_RING_TEXT(refusal_text_, "skew_ring_refusal_text");
    SKEW_RING_TEXT(ring_text_, "skew_ring_ring_text");
    SKEW_RING_TEXT(lane_text_, "skew_ring_lane_text");
    SKEW_RING_TEXT(marks_text_, "skew_ring_marks_text");
    SKEW_RING_TEXT(heat_badge_, "skew_ring_heat");
    SKEW_RING_TEXT(last_text_, "skew_ring_last_text");
    SKEW_RING_TEXT(continue_text_, "skew_ring_continue_text");
    SKEW_RING_TEXT(error_, "skew_ring_error");
    SKEW_RING_TEXT(title_, "skew_ring_title");
    SKEW_RING_TEXT(detail_, "skew_ring_detail");
    SKEW_RING_TEXT(spot_, "skew_ring_spot");
    SKEW_RING_TEXT(nominal_, "skew_ring_nominal");
    SKEW_RING_TEXT(readings_[0], "skew_ring_reading_1");
    SKEW_RING_TEXT(readings_[1], "skew_ring_reading_2");
    SKEW_RING_TEXT(readings_[2], "skew_ring_reading_3");
    SKEW_RING_TEXT(why_, "skew_ring_why");
    SKEW_RING_TEXT(message_, "skew_ring_message");
    SKEW_RING_TEXT(skew_, "skew_ring_skew");
    SKEW_RING_TEXT(skew_detail_, "skew_ring_skew_detail");
    SKEW_RING_TEXT(size_, "skew_ring_size");
    SKEW_RING_TEXT(size_detail_, "skew_ring_size_detail");
    SKEW_RING_TEXT(walls_, "skew_ring_walls");
    SKEW_RING_TEXT(walls_detail_, "skew_ring_walls_detail");
    SKEW_RING_TEXT(note_, "skew_ring_note");
    SKEW_RING_TEXT(back_, "skew_ring_back");
    SKEW_RING_TEXT(skip_, "skew_ring_skip");
    SKEW_RING_TEXT(primary_, "skew_ring_primary");
#undef SKEW_RING_TEXT
    save_.init_subjects();
    subjects_initialized_ = true;
}

// Storage

void SkewRingRunner::load(IMoonrakerAPI& api) {
    save_.forget_saved();
    if (stage_ == SkewRingStage::Result || stage_ == SkewRingStage::Save) {
        save_.refresh_saved(); // on screen now, and Klipper's restart after a save ends up here
    }
    if (unsaved_) {
        store();
        return;
    }
    changed_ = false;
    api.database_get_item(
        kSkewRingDbNamespace, kSkewRingDbKey,
        lifetime_.bg_cb("SkewRingRunner::load",
                        [this, gen = ++load_gen_](const json& doc) {
                            if (gen != load_gen_ || changed_ ||
                                json_util::read_integer_field(doc, "version") != kStoreVersion) {
                                return;
                            }
                            current_ = record_from_json(doc, "current");
                            last_ = record_from_json(doc, "last");
                            resume_print(doc);
                            spdlog::debug("{} Loaded: current {}, last {}", kLogTag,
                                          current_.has_value(), last_.has_value());
                            publish();
                        }),
        [](const MoonrakerError& err) {
            spdlog::debug("[SkewRing] Nothing stored: {}", err.message);
        });
}

void SkewRingRunner::store() {
    changed_ = true;
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        unsaved_ = true;
        return;
    }
    const json doc = {{"version", kStoreVersion},
                      {"current", record_to_json(current_)},
                      {"last", record_to_json(last_)},
                      {"printing", printing_ ? json{{"ring_mm", printing_ring_},
                                                    {"material", printing_material_},
                                                    {"max_accel", printing_max_accel_}}
                                             : json(nullptr)}};
    api->database_post_item(
        kSkewRingDbNamespace, kSkewRingDbKey, doc,
        lifetime_.bg_cb("SkewRingRunner::stored", [this]() { unsaved_ = false; }),
        lifetime_.bg_cb("SkewRingRunner::store_failed", [this](const MoonrakerError& err) {
            spdlog::warn("{} Could not store the readings: {}", kLogTag, err.message);
            unsaved_ = true;
        }));
}

// The printer

bool SkewRingRunner::job_holds() const {
    return job_holds_machine(state_.print_state().get_print_lifecycle());
}

float SkewRingRunner::nozzle_mm() const {
    const std::string& extruder = state_.temperature_state().active_extruder_name();
    return static_cast<float>(
        nozzle_size::head_nozzle(nozzle_size::inputs_from_state(state_),
                                 tool_number_for_extruder(extruder).value_or(0))
            .value_or(nozzle_size::kDefaultNozzleMm));
}

std::vector<int> SkewRingRunner::rings_that_fit() const {
    std::vector<int> rings;
    if (const auto area = tuning::print_area_of(state_)) {
        const double room = std::min(area->x_max - area->x_min, area->y_max - area->y_min);
        for (const int ring : skew_ring::kRingSizesMm) {
            if (ring + skew_ring::kTabsMm <= room) {
                rings.push_back(ring);
            }
        }
    }
    return rings;
}

SkewRingRefusal SkewRingRunner::can_print() const {
    if (job_holds()) {
        return SkewRingRefusal::JobHoldsMachine;
    }
    const FilamentOpHeater* heater = get_filament_op_heater();
    if (!printer_reachable(state_) || (heater && heater->pending())) {
        return SkewRingRefusal::NotReady;
    }
    const auto rings = rings_that_fit();
    if (rings.empty()) {
        return SkewRingRefusal::NoRing;
    }
    if (!skew_ring::toolpath_asset(nozzle_mm(), rings.front())) {
        return SkewRingRefusal::NoToolpath;
    }
    if (std::fabs(state_.get_discovery().filament_diameter_mm() - 1.75f) > kDiameterToleranceMm) {
        return SkewRingRefusal::Filament;
    }
    return SkewRingRefusal::Ok;
}

std::vector<helix::AvailableSlot> SkewRingRunner::lanes() const {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || backend->is_bypass_active() || ToolState::instance().has_multiple_extruders()) {
        return {};
    }
    auto slots = AmsState::instance().collect_available_slots();
    const auto unusable = [backend](const helix::AvailableSlot& s) {
        return s.is_empty || s.is_external_spool() || !s.unavailable_reason.empty() ||
               s.current_tool_mapping < 0 || !lane_temps(backend->get_slot_info(s.slot_index));
    };
    slots.erase(std::remove_if(slots.begin(), slots.end(), unusable), slots.end());
    return slots;
}

std::optional<helix::AvailableSlot> SkewRingRunner::lane() const {
    const auto slots = lanes();
    if (slots.empty()) {
        return std::nullopt;
    }
    if (const auto picked = find_lane(slots, lane_)) {
        return picked;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend->is_filament_loaded()) {
        if (const auto loaded = find_lane(slots, backend->get_current_slot())) {
            return loaded;
        }
    }
    return slots.front();
}

std::vector<helix::AvailableSlot> SkewRingRunner::marks_lanes() const {
    const auto ring = lane();
    if (!ring) {
        return {};
    }
    auto slots = lanes();
    const auto unlike = [&ring](const helix::AvailableSlot& s) {
        // One tool feeds one lane, so a lane on the ring's own tool cannot be changed to.
        return s.current_tool_mapping == ring->current_tool_mapping ||
               !filament::find_material(s.material) || !filament::find_material(ring->material) ||
               !filament::are_materials_compatible(s.material, ring->material);
    };
    slots.erase(std::remove_if(slots.begin(), slots.end(), unlike), slots.end());
    return slots;
}

std::optional<helix::AvailableSlot> SkewRingRunner::marks_lane() const {
    return marks_lane_ ? find_lane(marks_lanes(), marks_lane_) : std::nullopt;
}

void SkewRingRunner::select_lane(int slot) {
    lane_ = slot;
    publish();
}

void SkewRingRunner::select_marks_lane(std::optional<int> slot) {
    marks_lane_ = slot;
    publish();
}

std::string SkewRingRunner::ring_material() const {
    const auto from = lane();
    return from ? from->material : presets::name(preset_);
}

tuning::MachineSetup SkewRingRunner::machine_setup() const {
    tuning::MachineSetup m;
    auto temps = presets::slot_temps(preset_);
    if (const auto from = lane()) {
        temps = lane_temps(AmsState::instance().get_backend()->get_slot_info(from->slot_index));
    }
    if (temps) {
        m.nozzle_temp = temps->nozzle;
        m.bed_temp = temps->bed;
    }
    m.heated_bed = state_.get_discovery().has_heater_bed();
    m.material = ring_material();
    m.heater = state_.temperature_state().active_extruder_name();
    if (m.heater.empty()) {
        m.heater = "extruder";
    }
    m.macros = test_print_macros();
    if (ToolState::instance().has_multiple_extruders()) {
        m.tool = tool_number_for_extruder(m.heater).value_or(0);
        const AmsBackend* backend = AmsState::instance().get_backend();
        // HEAD_LABEL_OK: with no AMS backend a tool is a head
        m.select_head_gcode = backend ? backend->head_select_gcode(m.tool)
                                      : "T" + std::to_string(m.tool); // DISPLAY_NUMBERING_OK: gcode
    }
    return m;
}

// Setup

void SkewRingRunner::prepare_setup() {
    if (stage_ == SkewRingStage::Preparing || stage_ == SkewRingStage::Printing ||
        stage_ == SkewRingStage::Cooling) {
        publish();
        return;
    }
    if (stage_ == SkewRingStage::Save && save_.page() == SkewSavePage::Applying) {
        publish();
        return;
    }
    save_.close();
    choosing_ = false;
    message_text_.clear();
    if (!lanes_observer_) {
        AmsState& ams = AmsState::instance();
        lanes_observer_ = observe<int>(
            ams.get_slots_version_subject(), this,
            [](SkewRingRunner* self, int) {
                if (self->stage_ == SkewRingStage::Setup) {
                    self->publish();
                }
            },
            ams.get_subjects_lifetime());
    }
    set_stage(SkewRingStage::Setup);
    save_.refresh_saved();
}

void SkewRingRunner::select_preset(int slot) {
    if (slot >= 0 && slot < presets::kPresetCount) {
        preset_ = slot;
        publish();
    }
}

void SkewRingRunner::print_ring() {
    if (stage_ != SkewRingStage::Setup) {
        return;
    }
    if (can_print() != SkewRingRefusal::Ok) {
        publish();
        return;
    }
    confirm_print(lv_tr("Print the ring?"),
                  current_ && has_readings(current_->session)
                      ? lv_tr("Clear the bed. The print takes about an hour and a half. Its "
                              "readings replace the "
                              "ones typed so far.")
                      : lv_tr("Clear the bed. The print takes about an hour and a half."),
                  [this]() { begin_print(); });
}

void SkewRingRunner::confirm_print(const char* title, const char* message,
                                   std::function<void()> on_yes) {
    // A picked lane is loaded by the print itself.
    if (!lane() && tower_head_empty(machine_setup().tool)) {
        error_text_ = lv_tr("The ring needs filament in the toolhead. Load it first.");
        set_stage(SkewRingStage::Setup);
        return;
    }
    std::string text = message;
    if (state_.get_discovery().has_skew_correction() && !save_.saved()) {
        text += " ";
        text += lv_tr("The ring turns skew correction off. If yours loads only when Klipper "
                      "starts, restart Klipper afterward.");
    }
    confirm_calibration_start(title, text.c_str(), lv_tr("Start"), lifetime_.token(),
                              std::move(on_yes));
}

void SkewRingRunner::print_again() {
    if (stage_ != SkewRingStage::Cooling || !inspecting_) {
        return;
    }
    confirm_print(lv_tr("Print the ring again?"),
                  lv_tr("Clean the plate and the nozzle tip first. Clear the bed."), [this]() {
                      inspecting_ = false;
                      watch_bed(false);
                      // The bad ring is not to be measured.
                      current_.reset();
                      store();
                      set_stage(SkewRingStage::Setup);
                      begin_print();
                  });
}

void SkewRingRunner::ring_good() {
    if (stage_ == SkewRingStage::Cooling && inspecting_) {
        inspecting_ = false;
        publish();
    }
}

void SkewRingRunner::begin_print() {
    if (stage_ != SkewRingStage::Setup) {
        return;
    }
    error_text_.clear();
    if (const auto refusal = can_print(); refusal != SkewRingRefusal::Ok) {
        spdlog::info("{} Print refused ({})", kLogTag, static_cast<int>(refusal));
        publish();
        return;
    }
    if (const std::string blocked = AmsState::instance().nozzle_heat_blocked_reason();
        !blocked.empty()) {
        fail_print(blocked);
        return;
    }
    skew_ring::PrintJob job;
    job.machine = machine_setup();
    if (job.machine.tool >= 0 && job.machine.select_head_gcode.empty()) {
        fail_print(lv_tr("The printer did not say how to pick up this toolhead yet. Try again once "
                         "its filament system has finished connecting."));
        return;
    }
    job.bed = *tuning::print_area_of(state_);
    job.fan_percent = tuning::fan_percent_for(job.machine.material);
    const int tool = tool_number_for_extruder(job.machine.heater).value_or(0);
    print_routing_.clear();
    if (const auto from = lane()) {
        const AmsBackend* backend = AmsState::instance().get_backend();
        const auto use = [&](const helix::AvailableSlot& s, std::optional<int>& file_tool) {
            file_tool = s.current_tool_mapping;
            print_routing_[s.current_tool_mapping] = s.slot_index;
            const float limit =
                max_flow::limit_for(s.material, backend->get_slot_info(s.slot_index).catalog_id,
                                    tool)
                    .mm3_s;
            // One limit for the whole file: the slower filament's. 0 is no limit known.
            if (limit > 0 && (job.max_flow_mm3_s <= 0 || limit < job.max_flow_mm3_s)) {
                job.max_flow_mm3_s = limit;
            }
        };
        use(*from, job.filament_tool);
        if (const auto marks = marks_lane()) {
            use(*marks, job.marks_tool);
        }
    } else {
        const int head = std::max(0, job.machine.tool);
        print_routing_[head] = head;
        const auto branded = MaterialSettingsManager::instance().get_preset_filament(preset_);
        job.max_flow_mm3_s =
            max_flow::limit_for(job.machine.material,
                                branded ? branded->filament_id : std::string(), tool)
                .mm3_s;
    }
    job.clear_skew = state_.get_discovery().has_skew_correction();
    job.define_object = state_.get_discovery().has_exclude_object();

    const int ring = rings_that_fit().front();
    const std::string dir = get_helix_cache_dir("skew_ring");
    if (dir.empty()) {
        fail_print(lv_tr("No room to write the print file."));
        return;
    }
    printing_ring_ = ring;
    printing_material_ = job.machine.material;
    printing_max_accel_ = 0.0;
    set_stage(SkewRingStage::Preparing);

    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        fail_print(lv_tr("No connection to the printer."));
        return;
    }
    const auto gen = ++print_gen_;
    api->advanced().get_machine_limits(
        lifetime_.bg_cb("SkewRingRunner::limits",
                        [this, job, ring, dir, gen](const MachineLimits& limits) {
                            if (gen == print_gen_ && stage_ == SkewRingStage::Preparing) {
                                auto limited = job;
                                limited.max_accel_mm_s2 = limits.max_accel;
                                printing_max_accel_ = limits.max_accel;
                                write_print(limited, ring, dir);
                            }
                        }),
        lifetime_.bg_cb("SkewRingRunner::limits_failed", [this, gen](const MoonrakerError& err) {
            // The print sets its own acceleration, so without the
            // printer's there would be none to put back.
            if (gen == print_gen_ && stage_ == SkewRingStage::Preparing) {
                fail_print(err.message);
            }
        }));
}

void SkewRingRunner::write_print(const skew_ring::PrintJob& job, int ring, const std::string& dir) {
    const auto asset = skew_ring::toolpath_asset(nozzle_mm(), ring);
    if (!asset) {
        fail_print(lv_tr("Could not write the print file."));
        return;
    }
    const std::string source = asset_path(*asset);
    const std::string out = dir + "/" + skew_ring::upload_filename();
    spdlog::info("{} Writing {} mm ring from {}", kLogTag, ring, source);
    // A megabyte of moves to unpack and place: off the UI thread.
    helix::http::HttpExecutor::slow().submit(
        [this, tok = lifetime_.token(), gen = print_gen_, job, source, out]() {
            std::ofstream file(out, std::ios::binary | std::ios::trunc);
            bool ok = file.good() &&
                      skew_ring::assemble(skew_ring::lines_of_file(source), job,
                                          [&file](std::string_view line) { file << line << '\n'; });
            file.close();
            ok = ok && file.good();
            tok.defer("SkewRingRunner::written", [this, ok, gen, out]() {
                if (gen != print_gen_ || stage_ != SkewRingStage::Preparing) {
                    return;
                }
                if (ok) {
                    upload(out);
                } else {
                    std::remove(out.c_str());
                    fail_print(lv_tr("Could not write the print file."));
                }
            });
        });
}

void SkewRingRunner::upload(const std::string& local_path) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        std::remove(local_path.c_str());
        fail_print(lv_tr("No connection to the printer."));
        return;
    }
    api->transfers().upload_file_from_path(
        "gcodes", skew_ring::upload_filename(), local_path,
        lifetime_.bg_cb("SkewRingRunner::uploaded",
                        [this, local_path, gen = print_gen_]() {
                            std::remove(local_path.c_str());
                            if (gen == print_gen_ && stage_ == SkewRingStage::Preparing) {
                                start_uploaded_print();
                            }
                        }),
        lifetime_.bg_cb("SkewRingRunner::upload_failed",
                        [this, local_path, gen = print_gen_](const MoonrakerError& err) {
                            std::remove(local_path.c_str());
                            if (gen == print_gen_ && stage_ == SkewRingStage::Preparing) {
                                fail_print(err.message);
                            }
                        }));
}

void SkewRingRunner::start_uploaded_print() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        fail_print(lv_tr("No connection to the printer."));
        return;
    }
    if (job_holds()) {
        delete_uploaded_file();
        fail_print(lv_tr("A print is already running."));
        return;
    }
    printing_ = true;
    store();
    // Watched before the start, so the first "printing" report cannot slip past.
    saw_printing_ = false;
    watch_job();
    auto on_failed = [this, gen = print_gen_](const std::string& message) {
        if (gen != print_gen_ || stage_ != SkewRingStage::Preparing) {
            return;
        }
        print_state_observer_.reset();
        start_observer_.reset();
        printing_ = false;
        store();
        delete_uploaded_file();
        fail_print(message.empty() ? std::string(lv_tr("The printer did not start the print."))
                                   : message);
    };
    const std::string file = skew_ring::upload_filename();
    // The ordinary start path, so a toolchanger's extruder map and the pre-start sends
    // apply as to any print.
    auto* select_panel = find_print_select_panel();
    if (auto* controller = select_panel ? select_panel->get_print_start_controller() : nullptr) {
        watch_start(on_failed);
        std::set<int> tools;
        for (const auto& [tool, slot] : print_routing_) {
            tools.insert(tool);
        }
        controller->initiate_reprint_with_routing(
            file, tools, print_routing_, []() {},
            [tok = lifetime_.token(), on_failed]() {
                tok.defer("SkewRingRunner::start_failed", [on_failed]() { on_failed({}); });
            });
        return;
    }
    api->job().start_print(
        file, []() {},
        lifetime_.bg_cb("SkewRingRunner::start_failed",
                        [on_failed](const MoonrakerError& err) { on_failed(err.message); }));
}

void SkewRingRunner::fail_print(const std::string& reason) {
    spdlog::warn("{} {}", kLogTag, reason);
    error_text_ = reason;
    set_stage(SkewRingStage::Failed);
}

void SkewRingRunner::put_back_max_accel() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || printing_max_accel_ <= 0.0) {
        return;
    }
    MachineLimits limits;
    limits.max_accel = printing_max_accel_;
    api->advanced().set_machine_limits(
        limits, []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[SkewRing] Could not put the acceleration limit back: {}", err.message);
        });
}

void SkewRingRunner::delete_uploaded_file() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    api->files().delete_file(
        "gcodes/" + skew_ring::upload_filename(), []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[SkewRing] Could not delete the print file: {}", err.message);
        });
}

// The job

void SkewRingRunner::watch_job() {
    // RAW_PRINT_STATE_OK: the run follows the printer's own job for the uploaded file,
    // from the edge Klipper accepts it to the edge it ends, error included.
    print_state_observer_ = observe_print_state(
        state_.print_state().get_print_state_enum_subject(), this,
        [](SkewRingRunner* self, PrintJobState s) { self->on_print_state(s); },
        state_.get_subjects_lifetime());
}

void SkewRingRunner::watch_start(std::function<void(const std::string&)> on_failed) {
    start_observer_ = observe<int>(
        state_.print_state().get_preparing_epoch_subject(), this,
        [on_failed = std::move(on_failed), armed = false](SkewRingRunner* self, int epoch) mutable {
            if (epoch != 0) {
                armed = true;
            } else if (armed && self->state_.print_state().last_preparing_exit() !=
                                    PreparingExit::Confirmed) {
                const auto fail = on_failed; // it drops this observer
                fail({});
            }
        },
        state_.get_subjects_lifetime());
}

void SkewRingRunner::resume_print(const json& doc) {
    const json* job = json_util::find_object(doc, "printing");
    if (!job || printing_ || stage_ != SkewRingStage::Setup) {
        return;
    }
    const int ring = json_util::safe_int(*job, "ring_mm");
    if (std::find(skew_ring::kRingSizesMm.begin(), skew_ring::kRingSizesMm.end(), ring) ==
        skew_ring::kRingSizesMm.end()) {
        return;
    }
    printing_ = true;
    printing_ring_ = ring;
    printing_material_ = json_util::safe_string(*job, "material");
    printing_max_accel_ = json_util::safe_double(*job, "max_accel");
    // Its file still named by the printer means the print ran, whatever became of it since.
    const std::string& file = state_.print_state().get_effective_print_filename();
    saw_printing_ = file.find(skew_ring::upload_filename()) != std::string::npos;
    if (saw_printing_) {
        set_stage(SkewRingStage::Printing);
    }
    watch_job();
}

void SkewRingRunner::on_print_state(PrintJobState job) {
    const std::string& file = state_.print_state().get_effective_print_filename();
    if (printer_has_job(job)) {
        if (!saw_printing_ && file.find(skew_ring::upload_filename()) != std::string::npos) {
            saw_printing_ = true;
            set_stage(SkewRingStage::Printing);
        }
        return;
    }
    // A finished state from an earlier print is still showing until ours starts.
    if (!saw_printing_) {
        return;
    }
    saw_printing_ = false;
    print_state_observer_.reset();
    start_observer_.reset();
    delete_uploaded_file();
    printing_ = false;
    if (job != PrintJobState::COMPLETE) {
        put_back_max_accel();
        store();
        error_text_ = job == PrintJobState::CANCELLED ? lv_tr("The ring print was canceled.")
                                                      : lv_tr("The ring print failed.");
        set_stage(SkewRingStage::Setup);
        return;
    }
    current_ =
        SkewRingRecord{printing_material_, std::time(nullptr), skew_ring::Session(printing_ring_)};
    store();
    // Klipper reports a print complete even when the part came off the plate.
    inspecting_ = true;
    begin_cooling();
    if (on_printed_) {
        on_printed_();
    }
}

// Cooling

int SkewRingRunner::bed_c() const {
    lv_subject_t* bed = state_.temperature_state().get_bed_temp_subject();
    return bed ? temperature_rules::deci_to_degrees(lv_subject_get_int(bed)) : 0;
}

void SkewRingRunner::watch_bed(bool on) {
    bed_observer_.reset();
    if (!on) {
        return;
    }
    if (lv_subject_t* bed = state_.temperature_state().get_bed_temp_subject()) {
        bed_observer_ = observe<int>(
            bed, this, [](SkewRingRunner* self, int) { self->publish(); },
            state_.get_subjects_lifetime());
    }
}

void SkewRingRunner::begin_cooling() {
    choosing_ = false;
    message_text_.clear();
    set_stage(SkewRingStage::Cooling);
    watch_bed(true);
}

void SkewRingRunner::skip_cooling() {
    if (stage_ != SkewRingStage::Cooling || inspecting_) {
        return;
    }
    watch_bed(false);
    set_stage(SkewRingStage::Measuring);
}

// Measuring

void SkewRingRunner::have_ring() {
    if (current_ && has_readings(current_->session)) {
        ConfirmOptions options;
        options.owner_token = lifetime_.token();
        modal_confirm(
            lv_tr("Start over?"), lv_tr("The readings typed so far are dropped."),
            ModalSeverity::Warning, lv_tr("Start over"), [this]() { new_ring(); }, options);
        return;
    }
    new_ring();
}

void SkewRingRunner::new_ring() {
    const auto rings = rings_that_fit();
    if (rings.size() == 1) {
        start_session(rings.front(), ring_material());
        return;
    }
    error_text_.clear();
    message_text_.clear();
    choosing_ = true;
    set_stage(SkewRingStage::Measuring);
}

void SkewRingRunner::choose_ring(int ring_mm) {
    const auto& sizes = skew_ring::kRingSizesMm;
    if (choosing_ && std::find(sizes.begin(), sizes.end(), ring_mm) != sizes.end()) {
        start_session(ring_mm, ring_material());
    }
}

void SkewRingRunner::start_session(int ring_mm, const std::string& material) {
    current_ = SkewRingRecord{material, std::time(nullptr), skew_ring::Session(ring_mm)};
    next_spot_.reset();
    choosing_ = false;
    error_text_.clear();
    message_text_.clear();
    store();
    set_stage(SkewRingStage::Measuring);
}

void SkewRingRunner::continue_measuring() {
    if (current_) {
        choosing_ = false;
        message_text_.clear();
        set_stage(SkewRingStage::Measuring);
    }
}

void SkewRingRunner::show_last() {
    if (last_) {
        set_stage(SkewRingStage::Result);
    }
}

void SkewRingRunner::enter(double mm) {
    if (stage_ != SkewRingStage::Measuring || choosing_ || !current_) {
        return;
    }
    // The keypad hands over a float; a caliper reads to hundredths.
    mm = std::round(mm * 1000.0) / 1000.0;
    skew_ring::Session& session = current_->session;
    const bool redoing = !session.earlier_readings().empty();
    const Side side = session.side();
    const size_t spot = session.index();
    const ReadingCheck check = session.enter(mm);
    message_text_ = skew_ring_reading_refusal(check, session.ring_mm(), side, mm);
    if (check != ReadingCheck::Ok) {
        spdlog::info("{} Reading {} refused ({})", kLogTag, mm, static_cast<int>(check));
        publish();
        return;
    }
    current_->time = std::time(nullptr);
    if (!redoing && session.another() == Another::Walls) {
        message_text_ = odd_walls_text(session.direction());
    } else if (!redoing && session.another() == Another::Contradiction) {
        message_text_ = session.side() == Side::Outside
                            ? lv_tr("The readings contradict each other. Measure the four outside "
                                    "spots again.")
                            : lv_tr("The readings contradict each other. Measure the four inside "
                                    "spots again.");
    } else {
        const size_t next = session.index();
        session.go_to(spot);
        if (session.wanted() == 0) {
            next_spot_ = next;
        } else {
            session.go_to(next);
        }
    }
    store();
    publish();
}

void SkewRingRunner::finish() {
    last_ = std::move(current_);
    current_.reset();
    store();
    const auto result = last_->session.result();
    if (IMoonrakerAPI* api = get_moonraker_api(); api && result) {
        const SkewRingWords words = skew_ring_words(*result, last_->session.uneven());
        calibration::CalibrationHistory::instance().record(
            *api, "skew_ring", words.skew,
            {{"skew", result->skew},
             {"scale", result->scale()},
             {"wall_offset_mm", result->wall_offset_mm}});
    }
    set_stage(SkewRingStage::Result);
}

void SkewRingRunner::back() {
    if (stage_ != SkewRingStage::Measuring) {
        return;
    }
    message_text_.clear();
    next_spot_.reset();
    if (choosing_ || !current_ || !current_->session.back()) {
        choosing_ = false;
        set_stage(SkewRingStage::Setup);
        return;
    }
    publish();
}

void SkewRingRunner::next() {
    if (stage_ != SkewRingStage::Measuring || !current_) {
        return;
    }
    skew_ring::Session& session = current_->session;
    const auto wanted = std::exchange(next_spot_, std::nullopt);
    if (session.done() && (wanted || session.index() + 1 == session.count())) {
        finish();
        return;
    }
    if (wanted ? session.go_to(*wanted) : session.forward()) {
        message_text_.clear();
        publish();
    }
}

void SkewRingRunner::clear() {
    if (stage_ == SkewRingStage::Measuring && current_) {
        current_->session.clear();
        next_spot_.reset();
        message_text_.clear();
        store();
        publish();
    }
}

void SkewRingRunner::measure_again() {
    if (stage_ == SkewRingStage::Result && last_) {
        start_session(last_->session.ring_mm(), last_->material);
    }
}

// Saving

bool SkewRingRunner::can_save() const {
    if (!last_ || last_->session.uneven()) {
        return false;
    }
    const auto result = last_->session.result();
    return result && skew_ring::skew_established(*result) && !result_saved();
}

bool SkewRingRunner::result_saved() const {
    const auto saved = save_.saved();
    const auto result = last_ ? last_->session.result() : std::nullopt;
    return saved && result && std::fabs(*saved - result->skew) < kSameSkew;
}

void SkewRingRunner::save_skew() {
    if (stage_ != SkewRingStage::Result || !can_save()) {
        return;
    }
    save_from_ = SkewRingStage::Result;
    stage_ = SkewRingStage::Save;
    save_.begin_save(last_->session.result()->skew);
}

void SkewRingRunner::remove_skew() {
    if (stage_ != SkewRingStage::Setup) {
        return;
    }
    save_from_ = SkewRingStage::Setup;
    stage_ = SkewRingStage::Save;
    save_.begin_remove();
}

void SkewRingRunner::close_save() {
    if (stage_ != SkewRingStage::Save || save_.page() == SkewSavePage::Applying) {
        return;
    }
    save_.close();
    set_stage(save_from_);
}

// Publishing

SkewRingButtons SkewRingRunner::buttons() const {
    using Act = SkewRingAct;
    SkewRingButtons b;
    b.back = {Act::Leave, lv_tr("Close")};
    switch (stage_) {
    case SkewRingStage::Setup:
    case SkewRingStage::Preparing:
    case SkewRingStage::Printing:
        break;
    case SkewRingStage::Cooling:
        if (inspecting_) {
            b.skip = {Act::PrintAgain, lv_tr("Print it again")};
            b.primary = {Act::RingGood, lv_tr("Yes")};
            break;
        }
        b.primary = {Act::SkipCooling,
                     bed_c() > 0 && bed_c() < kCoolBedC ? lv_tr("Measure") : lv_tr("Skip")};
        break;
    case SkewRingStage::Save:
        b.back = {};
        switch (save_.page()) {
        case SkewSavePage::Reading:
            b.back = {Act::SaveClose, lv_tr("Cancel")};
            break;
        case SkewSavePage::Preview:
            b.back = {Act::SaveClose, lv_tr("Cancel")};
            b.primary = {Act::SaveConfirm, save_.removing() ? lv_tr("Remove and restart")
                                                            : lv_tr("Save and restart")};
            break;
        case SkewSavePage::Refused:
        case SkewSavePage::Finished:
            b.primary = {Act::SaveClose, lv_tr("Done")};
            break;
        case SkewSavePage::Closed:
        case SkewSavePage::Applying:
            break;
        }
        break;
    case SkewRingStage::Measuring:
        b.back = {Act::Back, lv_tr("Back")};
        if (!choosing_ && current_) {
            const skew_ring::Session& s = current_->session;
            if (!s.readings().empty()) {
                b.skip = {Act::Clear, lv_tr("Measure again")};
            }
            if (s.wanted() > 0) {
                b.primary = {Act::EnterReading, fmt::format(fmt::runtime(lv_tr("Enter reading {}")),
                                                            s.readings().size() + 1)};
            } else {
                b.primary = {Act::Next, lv_tr("Next")};
            }
        }
        break;
    case SkewRingStage::Result:
        b.back = {};
        b.skip = {Act::MeasureAgain, lv_tr("Measure again")};
        b.primary = {Act::Leave, lv_tr("Done")};
        if (can_save()) {
            b.back = {Act::Leave, lv_tr("Done")};
            b.primary = {Act::SaveSkew, lv_tr("Save skew")};
        }
        break;
    case SkewRingStage::Failed:
        b.primary = {Act::ToSetup, lv_tr("OK")};
        break;
    }
    return b;
}

void SkewRingRunner::set_stage(SkewRingStage stage) {
    stage_ = stage;
    publish();
}

void SkewRingRunner::publish() {
    if (!subjects_initialized_) {
        return;
    }
    publish_setup();
    publish_measure();
    publish_result();
    publish_cooling();
    publish_buttons();
    error_.set(error_text_);
    lv_subject_set_int(&has_error_, error_text_.empty() ? 0 : 1);
    // Last: the page the stage shows is complete when it appears.
    lv_subject_set_int(&stage_subject_, static_cast<int>(stage_));
}

void SkewRingRunner::publish_setup() {
    const auto refusal = can_print();
    refusal_text_.set(refusal_message(refusal));
    lv_subject_set_int(&refusal_, static_cast<int>(refusal));
    lv_subject_set_int(&preset_subject_, preset_);
    const auto rings = rings_that_fit();
    ring_text_.set(rings.empty() ? std::string()
                                 : fmt::format(fmt::runtime(lv_tr("{} mm ring")), rings.front()));
    publish_lanes();
    const int nozzle = machine_setup().nozzle_temp;
    heat_badge_.set(nozzle > 0 ? fmt::format(fmt::runtime(lv_tr("heats to {}")),
                                             units::format_display_temp(nozzle))
                               : std::string());
    lv_subject_set_int(&has_session_, current_ ? 1 : 0);
    continue_text_.set(lv_tr("Continue measuring"));
    std::string last;
    if (last_) {
        if (const auto result = last_->session.result()) {
            last = fmt::format(fmt::runtime(lv_tr("Last result, {}: {}")), date_text(last_->time),
                               skew_ring_words(*result, last_->session.uneven()).skew);
        }
    }
    last_text_.set(last);
    lv_subject_set_int(&has_last_, last.empty() ? 0 : 1);
}

void SkewRingRunner::publish_lanes() {
    const auto ring = lane();
    const auto marks = marks_lane();
    if (ring) {
        lane_text_.set(helix::FilamentMapper::format_slot_label(*ring));
        lv_subject_set_int(&lane_color_, static_cast<int>(ring->color_rgb));
    }
    marks_text_.set(marks ? helix::FilamentMapper::format_slot_label(*marks)
                          : std::string(lv_tr("Same as the ring")));
    if (marks) {
        lv_subject_set_int(&marks_color_, static_cast<int>(marks->color_rgb));
    }
    lv_subject_set_int(&has_marks_, marks ? 1 : 0);
    lv_subject_set_int(&has_marks_lanes_, marks_lanes().empty() ? 0 : 1);
    lv_subject_set_int(&has_lanes_, ring ? 1 : 0);
}

void SkewRingRunner::publish_measure() {
    lv_subject_set_int(&choosing_subject_, choosing_ ? 1 : 0);
    std::string title;
    std::string detail;
    std::string spot;
    std::string nominal;
    std::string why;
    int direction = -1;
    if (stage_ == SkewRingStage::Preparing) {
        title = lv_tr("Preparing the print");
    } else if (stage_ == SkewRingStage::Printing) {
        title = lv_tr("Printing the ring");
        detail = lv_tr("Watch it on the print status screen. This screen comes back when it ends.");
    } else if (stage_ == SkewRingStage::Failed) {
        title = lv_tr("The ring was not printed");
    } else if (stage_ == SkewRingStage::Save) {
        title = save_.heading();
    } else if (stage_ == SkewRingStage::Cooling && inspecting_) {
        title = lv_tr("Did the ring come out flat and in one piece?");
    } else if (stage_ == SkewRingStage::Cooling) {
        title = lv_tr("Let the ring cool");
        detail = lv_tr("Take it off when it is cool. The side with the letter F is the front.");
    } else if (stage_ == SkewRingStage::Measuring && choosing_) {
        title = lv_tr("Which ring do you have?");
        detail = lv_tr("Its two sizes are printed beside the letter F.");
    } else if (stage_ == SkewRingStage::Measuring && current_) {
        const skew_ring::Session& s = current_->session;
        title = fmt::format(fmt::runtime(lv_tr("Measure {} of {}")), s.index() + 1, s.count());
        spot = spot_name(s.direction(), s.side());
        nominal = fmt::format(fmt::runtime(lv_tr("About {:.0f} mm")), s.nominal());
        const auto& readings = s.readings();
        for (size_t i = 0; i < readings_.size(); ++i) {
            // Three tiles share the row, so the third's name is a short one.
            readings_[i].set(i < readings.size() ? fmt::format("{:.2f}", readings[i])
                             : i < skew_ring::kReadingsWanted
                                 ? fmt::format(fmt::runtime(lv_tr("Reading {}")), i + 1)
                                 : std::string(lv_tr("Third")));
        }
        // Past the last tile when the spot is full, so none is marked.
        lv_subject_set_int(&slot_,
                           static_cast<int>(s.wanted() == 0 ? readings_.size() : readings.size()));
        lv_subject_set_int(&slots_, static_cast<int>(std::max(skew_ring::kReadingsWanted,
                                                              readings.size() + s.wanted())));
        switch (s.another()) {
        case Another::Spread:
            why = lv_tr("These differ by more than 0.10 mm. Take one more.");
            break;
        case Another::Contradiction:
        case Another::Walls:
            why = fmt::format(fmt::runtime(lv_tr("Measuring again. Before: {}")),
                              readings_text(s.earlier_readings()));
            break;
        case Another::None:
            if (s.wanted() != 0) {
                why = lv_tr("Lift the caliper off between readings.");
            }
            break;
        }
        direction = static_cast<int>(s.direction());
        lv_subject_set_int(&side_, static_cast<int>(s.side()));
        lv_subject_set_int(&ring_subject_, s.ring_mm());
    }
    title_.set(title);
    detail_.set(detail);
    spot_.set(spot);
    nominal_.set(nominal);
    why_.set(why);
    message_.set(stage_ == SkewRingStage::Measuring ? message_text_ : std::string());
    lv_subject_set_int(&has_message_, message_text_.empty() ? 0 : 1);
    lv_subject_set_int(&direction_, direction);
}

void SkewRingRunner::publish_cooling() {
    if (stage_ != SkewRingStage::Cooling) {
        return;
    }
    const int bed = bed_c();
    spot_.set(bed > 0 && !inspecting_
                  ? fmt::format(fmt::runtime(lv_tr("Bed {}")), units::format_display_temp(bed))
                  : std::string());
    lv_subject_set_int(&ring_subject_, current_ ? current_->session.ring_mm() : printing_ring_);
}

void SkewRingRunner::publish_result() {
    lv_subject_set_int(&result_saved_, result_saved() ? 1 : 0);
    SkewRingWords words;
    if (last_) {
        if (const auto result = last_->session.result()) {
            words = skew_ring_words(*result, last_->session.uneven());
        }
    }
    skew_.set(words.skew);
    skew_detail_.set(words.skew_detail);
    size_.set(words.size);
    size_detail_.set(words.size_detail);
    walls_.set(words.walls);
    walls_detail_.set(words.walls_detail);
    note_.set(words.note);
    lv_subject_set_int(&has_walls_, words.walls.empty() ? 0 : 1);
    lv_subject_set_int(&has_note_, words.note.empty() ? 0 : 1);
}

void SkewRingRunner::publish_buttons() {
    const SkewRingButtons b = buttons();
    // A hidden button keeps its words, so nothing flickers on the way out.
    const auto show = [](const SkewRingButton& button, auto& text, lv_subject_t* hidden) {
        const bool shown = button.act != SkewRingAct::None;
        if (shown) {
            text.set(button.label);
        }
        lv_subject_set_int(hidden, shown ? 0 : 1);
    };
    show(b.back, back_, &back_hidden_);
    show(b.skip, skip_, &skip_hidden_);
    show(b.primary, primary_, &primary_hidden_);
}

} // namespace helix::ui
