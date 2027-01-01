// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_pa_pattern_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_overlay_pa_tuning.h"
#include "ui_pa_pattern.h"
#include "ui_toast_manager.h"

#include "active_material_provider.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "filament_database.h"
#include "gcode_footer_summary.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "i_moonraker_api.h"
#include "material_z_offset_state.h"
#include "max_flow.h"
#include "preset_materials.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "setting_rules.h"
#include "tool_state.h"
#include "translation_loader.h"
#include "tune_controller.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <memory>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kRunDbKey = "pressure_advance_run";
/// An extruder at more than this has a Bowden tube.
constexpr float kDirectDriveMostK = 0.15f;
/// The jobs looked through for a sliced file, and how many of their files are read.
constexpr int kJobs = 20;
constexpr size_t kFilesRead = 3;
/// The frame, the numbers and the prime line print within this.
constexpr double kSafeFlowMm3S = 8.0;

tuning::GeneratedPrint with_safe_flow(tuning::GeneratedPrint p) {
    p.safe_flow_mm3_s = std::min(kSafeFlowMm3S, p.max_flow_mm3_s);
    return p;
}

std::optional<tuning::PrintPlan> plan_print(const tuning::GeneratedPrint& p,
                                            const std::vector<double>& values) {
    // The file has to put the printer's own value back.
    return p.pressure_advance ? pa_pattern::plan(with_safe_flow(p), values) : std::nullopt;
}

std::string generate(const tuning::GeneratedPrint& p, const std::vector<double>& values) {
    return pa_pattern::generate_gcode(with_safe_flow(p), values);
}

} // namespace

PaPatternOverlay& get_pa_pattern_overlay() {
    return lazy_global<PaPatternOverlay>("PaPatternOverlay");
}

PaPatternOverlay::PaPatternOverlay()
    : LabeledTestOverlay({"[PaPattern]", "pa_test", kRunDbKey, "values", pa_pattern::kMinVs,
                          pa_pattern::kMaxVs, pa_pattern::is_plausible,
                          pa_pattern::upload_filename(), "; v ", plan_print, generate}) {}

void PaPatternOverlay::init_test_subjects() {
    UI_MANAGED_SUBJECT_INT(picked_subject_, -1, "pa_test_picked", subjects_);
    UI_MANAGED_SUBJECT_INT(saving_subject_, 0, "pa_test_saving", subjects_);
    UI_MANAGED_SUBJECT_INT(has_models_, 0, "pa_test_has_models", subjects_);
    UI_MANAGED_SUBJECT_STRING(value_, value_buf_, "", "pa_test_value", subjects_);
    UI_MANAGED_SUBJECT_STRING(save_text_, save_buf_, "", "pa_test_save_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(target_, target_buf_, "", "pa_test_target", subjects_);
    UI_MANAGED_SUBJECT_STRING(pace_, pace_buf_, "", "pa_test_pace", subjects_);
    StaticSubjectRegistry::instance().register_deinit("PaPatternOverlay", []() {
        if (auto* self = lazy_global_if_exists<PaPatternOverlay>()) {
            self->deinit_subjects();
        }
    });
}

void PaPatternOverlay::register_callbacks() {
    LabeledTestOverlay::register_callbacks();
    register_xml_callbacks({
        {"on_pa_test_v",
         [](lv_event_t* e) {
             get_pa_pattern_overlay().pick(pa_pattern_tapped(lv_event_get_current_target_obj(e)));
         }},
        {"on_pa_test_step",
         [](lv_event_t* e) { get_pa_pattern_overlay().step_pick(event_user_int(e).value_or(0)); }},
        {"on_pa_test_save", [](lv_event_t*) { get_pa_pattern_overlay().save(); }},
        {"on_pa_test_models",
         [](lv_event_t*) { open_pa_tuning_overlay(lv_screen_active(), get_moonraker_api()); }},
    });
}

void PaPatternOverlay::before_show() {
    find_walls();
    find_target();
    LabeledTestOverlay::before_show();
}

void PaPatternOverlay::on_activate() {
    LabeledTestOverlay::on_activate();
    find_target();
}

// The print's settings

bool PaPatternOverlay::nonlinear() const {
    return get_printer_state()
        .temperature_state()
        .extruder_pa_model(printer_.machine_setup().heater)
        .nonlinear();
}

void PaPatternOverlay::complete(tuning::GeneratedPrint& p) const {
    p.outer_wall_mm_s = wall_mm_s_;
    p.outer_wall_accel_mm_s2 = wall_accel_mm_s2_;
    const auto& temps = get_printer_state().temperature_state();
    // A plain value would replace part of a nonlinear model.
    if (const auto k = temps.extruder_pressure_advance(p.heater);
        k && !temps.extruder_pa_model(p.heater).nonlinear()) {
        p.pressure_advance = static_cast<double>(*k);
    }
}

void PaPatternOverlay::find_walls() {
    wall_mm_s_ = 0.0;
    wall_accel_mm_s2_ = 0.0;
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !api->transfers().supports_tail_reads()) {
        return;
    }
    api->history().get_history_list(
        kJobs, 0, 0.0, 0.0,
        object_lifetime_.bg_cb("PaPatternOverlay::jobs",
                               [this](const std::vector<PrintHistoryJob>& jobs, uint64_t) {
                                   std::vector<std::string> files;
                                   for (const auto& job : jobs) {
                                       if (job.exists && files.size() < kFilesRead &&
                                           !tuning::is_tuner_print(job.filename) &&
                                           std::find(files.begin(), files.end(), job.filename) ==
                                               files.end()) {
                                           files.push_back(job.filename);
                                       }
                                   }
                                   read_walls(files, 0);
                               }),
        [](const MoonrakerError& err) {
            spdlog::debug("[PaPattern] No job history: {}", err.message);
        });
}

void PaPatternOverlay::read_walls(const std::vector<std::string>& files, size_t at) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || at >= files.size()) {
        return;
    }
    const auto next = [this, files, at]() { read_walls(files, at + 1); };
    api->transfers().download_file_tail(
        "gcodes", files[at], gcode::kGcodeTailWindowDefault,
        object_lifetime_.bg_cb(
            "PaPatternOverlay::walls",
            [this, next, file = files[at]](const std::string& tail) {
                const auto sliced = gcode::parse_gcode_footer_summary(tail);
                if (!sliced.outer_wall_speed_mm_s) {
                    next();
                    return;
                }
                wall_mm_s_ = static_cast<double>(*sliced.outer_wall_speed_mm_s);
                wall_accel_mm_s2_ =
                    static_cast<double>(sliced.outer_wall_accel_mm_s2.value_or(0.0f));
                spdlog::info("[PaPattern] Outer walls of {}: {:.0f} mm/s, {:.0f} mm/s²", file,
                             wall_mm_s_, wall_accel_mm_s2_);
                publish();
            }),
        object_lifetime_.bg_cb("PaPatternOverlay::walls_failed", [next](const MoonrakerError& err) {
            spdlog::debug("[PaPattern] No file end: {}", err.message);
            next();
        }));
}

std::string PaPatternOverlay::pace_text() const {
    const auto p = params();
    const auto pace = pa_pattern::pace(p);
    const std::string speed = max_flow::speed_label(static_cast<float>(pace.mm_s));
    if (pace.held_by_flow) {
        return fmt::format(
            fmt::runtime(lv_tr("• At {}, the most this filament's max flow allows.")), speed);
    }
    return fmt::format(fmt::runtime(wall_mm_s_ > 0.0
                                        ? lv_tr("• At {}, from your last sliced print's walls.")
                                        : lv_tr("• At {}: no sliced print to take a speed from.")),
                       speed);
}

// The range

tuning::ValueRange PaPatternOverlay::clamped(tuning::ValueRange range) const {
    return pa_pattern::clamped(range);
}

tuning::ValueRange PaPatternOverlay::default_range() const {
    const auto k = get_printer_state().temperature_state().extruder_pressure_advance(
        printer_.machine_setup().heater);
    return k.value_or(0.0f) > kDirectDriveMostK ? pa_pattern::kBowdenRange
                                                : pa_pattern::kDirectDriveRange;
}

std::vector<double> PaPatternOverlay::values_over(const tuning::ValueRange& range) const {
    return pa_pattern::values_over(range);
}

double PaPatternOverlay::stepped(double value, int steps) const {
    return value + steps * (range().high > 0.2 ? 0.1 : 0.01);
}

LabeledTestOverlay::Typing PaPatternOverlay::typing(End) const {
    return {0.0, pa_pattern::kHighestK, 3, ""};
}

std::string PaPatternOverlay::value_label(double value) const {
    return pa_pattern::value_text(value);
}

std::string PaPatternOverlay::source_text() const {
    return default_range().high > pa_pattern::kDirectDriveRange.high
               ? lv_tr("The usual range with a Bowden tube")
               : lv_tr("The usual range for direct drive");
}

// The print

const char* PaPatternOverlay::confirm_title() const {
    return lv_tr("Print the pressure advance test?");
}

const char* PaPatternOverlay::confirm_message() const {
    return lv_tr("Clear the bed first.");
}

std::string PaPatternOverlay::no_plan_text() const {
    if (nonlinear()) {
        return lv_tr("This printer runs a nonlinear pressure advance model, which this test would "
                     "overwrite.");
    }
    if (!params().pressure_advance) {
        return lv_tr("The printer does not report its pressure advance.");
    }
    return LabeledTestOverlay::no_plan_text();
}

std::string PaPatternOverlay::cut_short_text() const {
    return lv_tr("The print did not finish, so there is nothing to judge.");
}

// The pick

void PaPatternOverlay::on_new_run() {
    picked_ = -1;
    find_target();
}

void PaPatternOverlay::pick(int v) {
    if (v >= 0 && v < static_cast<int>(run_.values.size()) && v != picked_) {
        picked_ = v;
        publish();
    }
}

void PaPatternOverlay::step_pick(int by) {
    const int last = static_cast<int>(run_.values.size()) - 1;
    pick(picked_ < 0 ? last / 2 : std::clamp(picked_ + by, 0, last));
}

std::vector<std::string> PaPatternOverlay::saved_materials() const {
    const auto known = filament::find_material(run_.material);
    const std::string material = known ? std::string(known->name) : run_.material;
    return run_.from_button ? presets::button_materials(material)
                            : std::vector<std::string>{material};
}

bool PaPatternOverlay::same_filament(const std::string& material) const {
    const auto known = filament::find_material(material);
    const auto ours = saved_materials();
    return std::find(ours.begin(), ours.end(), known ? std::string(known->name) : material) !=
           ours.end();
}

std::optional<pa::LaneTarget> PaPatternOverlay::printed_lane() const {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || run_.slot < 0) {
        return std::nullopt;
    }
    SlotInfo slot = backend->get_slot_info(run_.slot);
    slot.global_index = run_.slot;
    // Another spool may sit there by now.
    return same_filament(slot.material) && std::max(0, slot.spoolman_id) == run_.spool_id &&
                   (run_.catalog_id.empty() || slot.catalog_id == run_.catalog_id)
               ? pa::lane_target(slot)
               : std::nullopt;
}

void PaPatternOverlay::find_target() {
    lane_.reset();
    spool_.reset();
    finding_ = false;
    const int gen = ++find_gen_;
    IMoonrakerAPI* api = get_moonraker_api();
    // A tag reader applies its own stored value and reads neither.
    lv_subject_t* tags_own = lv_xml_get_subject(nullptr, "spool_tags_owns_pa");
    if (run_.values.empty() || !api || (tags_own && lv_subject_get_int(tags_own) == 1)) {
        return;
    }
    lane_ = printed_lane();
    if (run_.spool_id == 0) {
        return; // the one active in Spoolman now need not be the one it printed from
    }
    finding_ = true;
    pa::find_result_spool(
        *api, run_.spool_id,
        object_lifetime_.bg_cb(
            "PaPatternOverlay::spool",
            [this, gen](pa::SpoolLookup found, const std::optional<SpoolInfo>& spool) {
                if (gen != find_gen_) {
                    return;
                }
                finding_ = false;
                if (found == pa::SpoolLookup::Found && spool && same_filament(spool->material)) {
                    spool_ = spool;
                }
                publish();
            }));
}

bool PaPatternOverlay::still_feeds() const {
    const auto nozzle = pa::nozzle_on(run_.extruder);
    if (nozzle && run_.nozzle_mm > 0.0 && std::fabs(*nozzle - run_.nozzle_mm) > 0.01) {
        return false;
    }
    const auto& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    if (run_.slot >= 0) {
        if (!backend || !lane_) {
            return false;
        }
        if (ToolState::instance().has_multiple_extruders()) {
            const auto feeding = ams.lane_feeding_tool(run_.head);
            return feeding && feeding->slot == run_.slot;
        }
        return backend->slot_is_actively_loaded(run_.slot);
    }
    if (get_printer_state().temperature_state().active_extruder_name() != run_.extruder ||
        (backend && !backend->is_bypass_active() && backend->is_filament_loaded())) {
        return false;
    }
    if (spool_ && run_.spool_id > 0) {
        const auto loaded = ams.get_external_spool_info();
        return loaded && loaded->spoolman_id == run_.spool_id;
    }
    const auto loaded = get_active_material();
    return spool_ || (loaded && same_filament(loaded->material_name));
}

PaPatternOverlay::Target PaPatternOverlay::target() const {
    if (lane_ || spool_) {
        return Target::Spool;
    }
    return material_zoffset::MaterialZOffsetState::instance().pa_ready() ? Target::Material
                                                                         : Target::Config;
}

std::string PaPatternOverlay::target_text() const {
    switch (target()) {
    case Target::Spool: {
        const std::string spool = spool_ ? spool_->display_name() : std::string();
        const std::string lane = lane_ ? lane_->label : std::string();
        return fmt::format(fmt::runtime(lv_tr("Saves to {}.")),
                           lane.empty() || spool.empty() ? lane + spool : lane + ", " + spool);
    }
    case Target::Material: {
        std::string names;
        for (const auto& name : saved_materials()) {
            names += (names.empty() ? "" : ", ") + name;
        }
        return fmt::format(fmt::runtime(lv_tr("Saves for {}.")), names);
    }
    case Target::Config:
        break;
    }
    return lv_tr("Saves to the printer config, for every filament.");
}

void PaPatternOverlay::save_failed(const std::string& why) {
    saving_ = false;
    spdlog::warn("[PaPattern] Could not save: {}", why);
    ToastManager::instance().show(ToastSeverity::ERROR, why.c_str(), 6000);
    publish();
}

void PaPatternOverlay::saved(double k, const std::string& note) {
    saving_ = false;
    const std::string text = pa_pattern::value_text(k);
    spdlog::info("[PaPattern] {} saved for {}: {}", text, run_.material, note);
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        calibration::CalibrationHistory::instance().record(
            *api, "pa_tuning", fmt::format("{} {}", run_.material, text),
            {{"material", run_.material}, {"k", k}});
        pa::SavedK record;
        record.k = static_cast<float>(k);
        record.extruder = run_.extruder;
        record.material = run_.material;
        record.updated = pa::utc_now_iso();
        pa::publish_result(*api, pa::with_spool(record, spool_));
    }
    ToastManager::instance().show(ToastSeverity::SUCCESS, note.c_str(), 4000);
    close_on_setup();
}

void PaPatternOverlay::save() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (saving_ || finding_ || picked_ < 0 || picked_ >= static_cast<int>(run_.values.size()) ||
        !api) {
        return;
    }
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("A print is running. Save the result after it ends."),
                                      5000);
        return;
    }
    if (lane_ && !printed_lane()) {
        find_target();
        publish();
        ToastManager::instance().show(
            ToastSeverity::WARNING,
            lv_tr("The lane holds another spool now. Check where it saves, then save again."),
            6000);
        return;
    }
    const double value = run_.values[static_cast<size_t>(picked_)];
    const auto k = static_cast<float>(value);
    saving_ = true;
    publish();
    const Target to = target();
    if (to == Target::Config) {
        // Before the restart, whose end sends a failed put-back again.
        const auto failed = [this, before = owns_pressure_advance(run_.extruder, k),
                             extruder = run_.extruder](const std::string& why) {
            if (before) {
                owns_pressure_advance(extruder, *before);
            }
            save_failed(why);
        };
        const bool started = applier_.apply(
            *api, settings_apply::rules::pressure_advance(run_.extruder, k),
            [this, value, failed](const settings_apply::Result& result) {
                switch (result.outcome) {
                case settings_apply::Outcome::Applied:
                    saved(value, lv_tr("Saved to the printer config. It survives a restart."));
                    break;
                case settings_apply::Outcome::SavedForNextRestart:
                    saved(value, lv_tr(settings_apply::saved_for_next_restart_message()));
                    break;
                case settings_apply::Outcome::Failed:
                    failed(result.error);
                    break;
                }
            });
        if (!started) {
            failed(lv_tr("Could not save the result."));
        }
        return;
    }
    // Neither of the others is read before the filament is loaded again or a print starts.
    if (still_feeds()) {
        owns_pressure_advance(run_.extruder, k);
        tune::set_pressure_advance(api, run_.extruder, k);
    }
    if (to == Target::Material) {
        const auto materials = saved_materials();
        auto left = std::make_shared<size_t>(materials.size());
        auto failed = std::make_shared<bool>(false);
        for (const auto& material : materials) {
            material_zoffset::MaterialZOffsetState::instance().save_pa(
                api, material, material_pa::linear_entry(k),
                [this, value, left, failed,
                 tok = object_lifetime_.token()](bool ok, const std::string& message) {
                    if (tok.expired() || *failed) {
                        return;
                    }
                    if (!ok) {
                        *failed = true;
                        save_failed(message);
                    } else if (--*left == 0) {
                        saved(value, message);
                    }
                });
        }
        return;
    }
    pa::SaveCallbacks done;
    done.saved = object_lifetime_.bg_cb(
        "PaPatternOverlay::saved", [this, value](const std::string& note) { saved(value, note); });
    done.spoolman_failed = object_lifetime_.bg_cb(
        "PaPatternOverlay::spoolman_failed", [this](const MoonrakerError& err) {
            save_failed(
                fmt::format(fmt::runtime(lv_tr("Failed to save to Spoolman: {}")), err.message));
        });
    done.lane_refused = [this]() { save_failed(lv_tr("The lane did not take the value.")); };
    pa::save_result(api, lane_, k,
                    run_.nozzle_mm > 0.0 ? std::optional(run_.nozzle_mm)
                                         : pa::nozzle_on(run_.extruder),
                    spool_, std::move(done));
}

// Publishing

void PaPatternOverlay::publish_test() {
    const bool any = picked_ >= 0 && picked_ < static_cast<int>(run_.values.size());
    const std::string value =
        any ? pa_pattern::value_text(run_.values[static_cast<size_t>(picked_)]) : std::string();
    lv_subject_set_int(&picked_subject_, any ? picked_ : -1);
    lv_subject_set_string(&value_, any ? value.c_str() : "–");
    lv_subject_set_string(&save_text_,
                          any ? fmt::format(fmt::runtime(lv_tr("Save {}")), value).c_str()
                              : lv_tr("Save"));
    lv_subject_set_string(&target_, run_.values.empty() ? "" : target_text().c_str());
    lv_subject_set_string(&pace_, pace_text().c_str());
    lv_subject_set_int(&saving_subject_, saving_ || finding_ ? 1 : 0);
    lv_subject_set_int(&has_models_, get_printer_state()
                                             .temperature_state()
                                             .extruder_pa_model(printer_.machine_setup().heater)
                                             .selectable()
                                         ? 1
                                         : 0);
    if (lv_obj_t* root = get_root()) {
        std::vector<std::string> numbers;
        for (size_t i = 0; i < run_.values.size(); ++i) {
            numbers.push_back(i % pa_pattern::kNumberEvery == 0
                                  ? pa_pattern::sign_text(run_.values[i])
                                  : std::string());
        }
        pa_pattern_set(lv_obj_find_by_name(root, "pa_test_pattern"), numbers, picked_);
    }
}

void resume_pa_pattern_test(IMoonrakerAPI& api) {
    resume_labeled_print(api, kRunDbKey, lazy_global_if_exists<PaPatternOverlay>(),
                         []() -> LabeledTestOverlay& { return get_pa_pattern_overlay(); });
}

void open_pa_pattern_overlay() {
    get_pa_pattern_overlay().open();
}

} // namespace helix::ui
