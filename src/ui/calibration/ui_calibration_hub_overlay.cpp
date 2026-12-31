// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_calibration_hub_overlay.h"

#include "ui_calibration_run_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_overlay_pa_tuning.h"
#include "ui_panel_calibration_pa.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "calibration_catalog_inputs.h"
#include "calibration_history_store.h"
#include "calibration_run.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "locale_formats.h"
#include "printer_discovery.h"
#include "printer_state.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "ui_max_flow_test_overlay.h"
#include "ui_test_cube_overlay.h"
#include "ui_wall_speed_test_overlay.h"

#include "load_cell_runner.h"
#include "rotation_distance_runner.h"
#include "skew_ring_runner.h"
#include "tip_forming_runner.h"
#endif

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstring>

namespace helix::ui {

bool tile_shows_reading(calibration::StepKind kind) {
    using calibration::StepKind;
    switch (kind) {
    // A routine's summary, when it has one, is the way it ran ("X belt").
    case StepKind::Firmware:
    case StepKind::ZOffset:
    case StepKind::Heaters:
    case StepKind::BedMesh:
    case StepKind::PressureAdvance:
    case StepKind::PressureAdvanceTuning:
    case StepKind::FirstLayerCoach:
    case StepKind::MaxFlow:
    case StepKind::WallSpeed:
        return true;
    // A result per axis, belt, screw, tool or band: the step's own screen shows it.
    case StepKind::InputShaper:
    case StepKind::BeltCompare:
    case StepKind::BedScrews:
    case StepKind::ToolOffsets:
    case StepKind::VerticalArtifact:
    case StepKind::VibrationCheck:
    case StepKind::TipForming:
    case StepKind::RotationDistance:
    case StepKind::SkewRing:
    case StepKind::TestCube:
    case StepKind::LoadCell:
        break;
    }
    return false;
}

TileStatus tile_status(const calibration::StepInfo& step, const calibration::HistoryEntry* last,
                       const std::string* in_config) {
    using calibration::Tier;
    if (last) {
        const auto date = calibration::parse_iso_date(last->date);
        const std::string when = date ? locale::format_localized_month_day(&*date) : last->date;
        const bool show_summary = !last->summary.empty() && tile_shows_reading(step.kind);
        std::string text = show_summary ? fmt::format(lv_tr("Done {} · {}"), when, last->summary)
                                        : fmt::format(lv_tr("Done {}"), when);
        return {std::move(text), TileTone::Done};
    }
    if (in_config) {
        // Both axes' shapers fill a half-width tile at 800x480 on their own;
        // they only ever come from the config, so they need no label.
        if (std::strcmp(step.id, "input_shaper") == 0) {
            return {*in_config, TileTone::Idle};
        }
        return {fmt::format(lv_tr("In config · {}"), *in_config), TileTone::Idle};
    }
    switch (step.tier) {
    case Tier::Required:
        return {lv_tr("Never run · required"), TileTone::Due};
    case Tier::Recommended:
        return {lv_tr("Never run"), TileTone::Due};
    case Tier::Optional:
        return {lv_tr("Never run · optional"), TileTone::Idle};
    case Tier::OnRequest:
        break;
    }
    return {lv_tr("Run when needed"), TileTone::Idle};
}

std::string guided_banner_text(int due, int minutes) {
    if (due == 1) {
        return fmt::format(lv_tr("1 step due · about {} min"), minutes);
    }
    if (due > 1) {
        return fmt::format(lv_tr("{} steps due · about {} min"), due, minutes);
    }
    return fmt::format(lv_tr("Nothing due · about {} min"), minutes);
}

/// The pressure advance tile reports the more recent of its two methods. Dates
/// have no time, so a same-day tie goes to the one recorded last this session,
/// else the measured run.
const calibration::HistoryEntry* latest_pa_history(const calibration::CalibrationHistory& history) {
    const auto* measured = history.entry("pressure_advance");
    const auto* printed = history.entry("pa_tuning");
    if (measured && printed) {
        if (printed->date != measured->date) {
            return printed->date > measured->date ? printed : measured;
        }
        return history.last_recorded() == "pa_tuning" ? printed : measured;
    }
    return measured ? measured : printed;
}

CalibrationHubOverlay& get_calibration_hub_overlay() {
    return helix::lazy_global<CalibrationHubOverlay>("CalibrationHubOverlay");
}

void CalibrationHubOverlay::init_subjects() {
    const auto& ids = calibration::all_step_ids();
    for (size_t i = 0; i < ids.size(); ++i) {
        names_[i * 3] = std::string("cal_shown_") + ids[i];
        names_[i * 3 + 1] = std::string("cal_tone_") + ids[i];
        names_[i * 3 + 2] = std::string("cal_status_") + ids[i];
        UI_MANAGED_SUBJECT_INT(shown_[i], 0, names_[i * 3].c_str(), subjects_);
        UI_MANAGED_SUBJECT_INT(tone_[i], 0, names_[i * 3 + 1].c_str(), subjects_);
        UI_MANAGED_SUBJECT_STRING(status_[i], status_bufs_[i], "", names_[i * 3 + 2].c_str(),
                                  subjects_);
    }
    UI_MANAGED_SUBJECT_INT(banner_shown_, 0, "cal_run_banner_shown", subjects_);
    UI_MANAGED_SUBJECT_STRING(banner_text_, banner_text_buf_, "", "cal_run_banner_text", subjects_);
    // Runs from StaticSubjectRegistry::deinit_all(), which may come after
    // StaticPanelRegistry has destroyed the overlay.
    // The history loads asynchronously and a guided run records into it, both
    // possibly while this screen is open.
    auto& history = calibration::CalibrationHistory::instance();
    history_obs_ = observe<int>(
        history.version_subject(), this, [](CalibrationHubOverlay* self, int) { self->refresh(); },
        history.version_lifetime());
    StaticSubjectRegistry::instance().register_deinit("CalibrationHubOverlay", []() {
        if (auto* self = helix::lazy_global_if_exists<CalibrationHubOverlay>()) {
            self->history_obs_.reset();
            self->subjects_.deinit_all();
            self->subjects_initialized_ = false;
        }
    });
}

void CalibrationHubOverlay::before_show() {
    refresh();
}

void CalibrationHubOverlay::on_activate() {
    OverlayBase::on_activate();
    refresh();
}

void CalibrationHubOverlay::refresh() {
    const auto steps = calibration::current_printer_steps(get_printer_state());
    const auto& history = calibration::CalibrationHistory::instance();
    const auto& in_config = get_printer_state().get_discovery().calibration_in_config();
    const auto& ids = calibration::all_step_ids();
    const auto pa_entry = calibration::pressure_advance_entry(steps);
    for (size_t i = 0; i < ids.size(); ++i) {
        const calibration::StepInfo* step = nullptr;
        for (const auto& s : steps) {
            if (std::strcmp(s.id, ids[i]) == 0) {
                step = &s;
                break;
            }
        }
        const bool is_pa_tile = std::strcmp(ids[i], "pressure_advance") == 0;
        if (is_pa_tile && pa_entry == calibration::PaEntry::PrintedTest) {
            for (const auto& s : steps) {
                if (s.kind == calibration::StepKind::PressureAdvanceTuning) {
                    step = &s;
                }
            }
        }
        lv_subject_set_int(&shown_[i], step ? 1 : 0);
        if (!step) {
            continue;
        }
        const auto found = in_config.find(step->id);
        const calibration::HistoryEntry* last =
            is_pa_tile ? latest_pa_history(history) : history.entry(step->id);
        // A past run says nothing while the printer reports the load cell uncalibrated.
        if (step->kind == calibration::StepKind::LoadCell &&
            step->tier == calibration::Tier::Required) {
            last = nullptr;
        }
        TileStatus status =
            tile_status(*step, last, found != in_config.end() ? &found->second : nullptr);
        // A routine stopped for a power cycle: its tile opens where it stopped.
        if (history.resume() && history.resume()->routine == step->id) {
            status = {lv_tr("Waiting to continue"), TileTone::Due};
        }
        lv_subject_set_int(&tone_[i], static_cast<int>(status.tone));
        lv_subject_set_string(&status_[i], status.text.c_str());
    }
    std::vector<calibration::StepInfo> picked;
    int due = 0;
    for (const auto& s : calibration::guided_run_steps(steps)) {
        if (calibration::picked_by_default(s)) {
            picked.push_back(s);
            due += history.entry(s.id) ? 0 : 1;
        }
    }
#if defined(HELIX_PLATFORM_ESP32)
    // The guided run is not in the firmware: its steps drive excluded panels.
    picked.clear();
#endif
    lv_subject_set_int(&banner_shown_, picked.empty() ? 0 : 1);
    lv_subject_set_string(&banner_text_,
                          guided_banner_text(due, calibration::total_minutes(picked)).c_str());
    spdlog::debug("[{}] {} calibration step(s)", get_name(), steps.size());
}

void init_calibration_hub_row_handler() {
    register_xml_callbacks({
        {"on_calibration_hub_clicked",
         [](lv_event_t*) { get_calibration_hub_overlay().show(lv_screen_active()); }},
        // The firmware hides the banner: the guided run is not in its build.
        // The tuner is not in the firmware's build, and its catalog row never applies there.
        {"on_pa_entry_clicked",
         [](lv_event_t*) {
#if defined(HELIX_PLATFORM_ESP32)
             show_feature_unavailable_toast();
#else
             const auto entry = calibration::pressure_advance_entry(
                 calibration::current_printer_steps(get_printer_state()));
             if (entry == calibration::PaEntry::Measured) {
                 open_pa_cal_panel(lv_screen_active());
             } else if (entry == calibration::PaEntry::PrintedTest) {
                 open_pa_tuning_overlay(lv_screen_active(), get_moonraker_api());
             }
#endif
         }},
        {"on_tip_forming_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_tip_forming_overlay();
#endif
         }},
        {"on_rotation_distance_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_rotation_distance_overlay();
#endif
         }},
        {"on_load_cell_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_load_cell_overlay();
#endif
         }},
        {"on_skew_ring_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_skew_ring_overlay();
#endif
         }},
        {"on_test_cube_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_test_cube_overlay();
#endif
         }},
        {"on_max_flow_test_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_max_flow_test_overlay();
#endif
         }},
        {"on_wall_speed_test_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             open_wall_speed_test_overlay();
#endif
         }},
        {"on_guided_calibration_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             get_calibration_run_overlay().open();
#endif
         }},
    });
}

} // namespace helix::ui
