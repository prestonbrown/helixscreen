// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_test_cube_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_info_qr_modal.h"
#include "ui_temperature_utils.h"

#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/data_root_resolver.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "filament_database.h"
#include "flow_ratio.h"
#include "pa_tower_start.h"
#include "print_area.h"
#include "print_job_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "test_cube_print.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

std::string refusal_message(ToolpathRefusal refusal, const tuning::MachineMacros& macros) {
    switch (refusal) {
    case ToolpathRefusal::Ok:
        break;
    case ToolpathRefusal::DoesNotFit:
        return lv_tr("The cube does not fit this bed.");
    case ToolpathRefusal::NoToolpath:
        return lv_tr("The cube prints with 0.2, 0.4, 0.6 and 0.8 mm nozzles only.");
    case ToolpathRefusal::Filament:
        return lv_tr("The cube is made for 1.75 mm filament.");
    case ToolpathRefusal::JobHoldsMachine:
        return lv_tr("A print holds the printer.");
    case ToolpathRefusal::NotReady:
        return lv_tr("The printer is not ready.");
    case ToolpathRefusal::StartCommands:
        return test_print_start_refusal(macros);
    case ToolpathRefusal::NoPreset:
        return lv_tr("No button matches the loaded filament. Pick one.");
    }
    return {};
}

void show_model_link() {
    InfoQrModal::Config config;
    config.icon = "printer_3d";
    config.title = lv_tr("Slice it yourself");
    config.message = lv_tr("Scan to get the cube's STL file.");
    config.url = std::string("https://") + test_cube::kModelLink;
    config.url_text = test_cube::kModelLink;
    config.quiet_zone = true;
    InfoQrModal::show_owned(config);
}

} // namespace

TestCubeOverlay& get_test_cube_overlay() {
    return lazy_global<TestCubeOverlay>("TestCubeOverlay");
}

TestCubeOverlay::TestCubeOverlay()
    : printer_(get_printer_state(), {{},
                                     [this]() { publish(); },
                                     [this](const std::string& reason) { set_error(reason); },
                                     [this](PrintJobState job) {
                                         IMoonrakerAPI* api = get_moonraker_api();
                                         if (job == PrintJobState::COMPLETE && api) {
                                             calibration::CalibrationHistory::instance().record(
                                                 *api, "test_cube", "", nlohmann::json::object());
                                         }
                                         publish();
                                     }}) {}

void TestCubeOverlay::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(busy_, 0, "test_cube_busy", subjects_);
    UI_MANAGED_SUBJECT_INT(refusal_, 0, "test_cube_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(has_error_, 0, "test_cube_has_error", subjects_);
    UI_MANAGED_SUBJECT_INT(preset_, 0, "test_cube_preset", subjects_);
    UI_MANAGED_SUBJECT_INT(has_lanes_, 0, "test_cube_has_lanes", subjects_);
    UI_MANAGED_SUBJECT_INT(lane_color_, 0, "test_cube_lane_color", subjects_);
    UI_MANAGED_SUBJECT_STRING(lane_text_, lane_buf_, "", "test_cube_lane_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(message_, message_buf_, "", "test_cube_message", subjects_);
    UI_MANAGED_SUBJECT_STRING(time_, time_buf_, "", "test_cube_time", subjects_);
    UI_MANAGED_SUBJECT_STRING(filament_, filament_buf_, "", "test_cube_filament", subjects_);
    UI_MANAGED_SUBJECT_STRING(heat_, heat_buf_, "", "test_cube_heat", subjects_);
    UI_MANAGED_SUBJECT_STRING(flow_, flow_buf_, "", "test_cube_flow", subjects_);
    UI_MANAGED_SUBJECT_STRING(primary_, primary_buf_, "", "test_cube_primary", subjects_);
    subjects_initialized_ = true;

    AmsState& ams = AmsState::instance();
    lanes_observer_ = observe<int>(
        ams.get_slots_version_subject(), this,
        [](TestCubeOverlay* self, int) { self->publish_if_visible(); },
        ams.get_subjects_lifetime());
    PrinterState& state = get_printer_state();
    lifecycle_observer_ = observe_print_lifecycle(
        state.print_state().get_print_lifecycle_subject(), this,
        [](TestCubeOverlay* self, PrintState) { self->publish_if_visible(); },
        state.get_subjects_lifetime());

    // Runs from StaticSubjectRegistry::deinit_all(), which may come after
    // StaticPanelRegistry has destroyed the overlay.
    StaticSubjectRegistry::instance().register_deinit("TestCubeOverlay", []() {
        if (auto* self = lazy_global_if_exists<TestCubeOverlay>()) {
            self->lanes_observer_.reset();
            self->lifecycle_observer_.reset();
            self->subjects_.deinit_all();
            self->subjects_initialized_ = false;
        }
    });
}

void TestCubeOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_test_cube_preset",
         [](lv_event_t* e) {
             get_test_cube_overlay().select_preset(event_user_int(e).value_or(0));
         }},
        {"on_test_cube_lane",
         [](lv_event_t* e) {
             get_test_cube_overlay().pick_lane(lv_event_get_current_target_obj(e));
         }},
        {"on_test_cube_flow",
         [](lv_event_t* e) { get_test_cube_overlay().step_flow(event_user_int(e).value_or(0)); }},
        {"on_test_cube_slice", [](lv_event_t*) { show_model_link(); }},
        {"on_test_cube_print", [](lv_event_t*) { get_test_cube_overlay().print_cube(); }},
    });
}

void TestCubeOverlay::before_show() {
    error_text_.clear();
    printer_.forget_filament_picks();
    publish();
}

void TestCubeOverlay::on_activate() {
    OverlayBase::on_activate();
    publish();
}

void TestCubeOverlay::select_preset(int slot) {
    printer_.select_preset(slot);
    publish();
}

void TestCubeOverlay::step_flow(int steps) {
    printer_.step_flow(steps);
    publish();
}

void TestCubeOverlay::pick_lane(lv_obj_t* row) {
    pick_toolpath_lane(row, printer_.lanes(), printer_.lane(), nullptr,
                       [this](std::optional<int> slot) {
                           if (slot) {
                               printer_.select_lane(*slot);
                               publish();
                           }
                       });
}

ToolpathRefusal TestCubeOverlay::refusal() const {
    const auto area = tuning::print_area_of(get_printer_state());
    return printer_.refusal(area && toolpath::fits(test_cube::kModel, test_cube::kSizeMm, *area),
                            test_cube::toolpath_asset(printer_.nozzle_mm()).has_value());
}

void TestCubeOverlay::print_cube() {
    if (printer_.preparing() || refusal() != ToolpathRefusal::Ok) {
        publish();
        return;
    }
    if (printer_.needs_filament()) {
        set_error(lv_tr("The cube needs filament in the toolhead. Load it first."));
        return;
    }
    confirm_test_print(lv_tr("Print the cube?"), lv_tr("Clear the bed first."),
                       printer_.machine_setup().macros, object_lifetime_.token(),
                       [this]() { begin_print(); });
}

void TestCubeOverlay::begin_print() {
    error_text_.clear();
    const auto asset = test_cube::toolpath_asset(printer_.nozzle_mm());
    if (refusal() != ToolpathRefusal::Ok || !asset) {
        publish();
        return;
    }
    ToolpathPrinter::Request request;
    request.model = &test_cube::kModel;
    request.asset = *asset;
    request.thumbnail_asset = test_cube::kThumbnailAsset;
    request.filename = test_cube::kUploadFilename;
    // Printing it again from the finished print or the history needs the file.
    request.keep_file = true;
    printer_.begin(request);
    publish();
}

void TestCubeOverlay::set_error(const std::string& reason) {
    error_text_ = reason;
    publish();
}

void TestCubeOverlay::publish_if_visible() {
    if (is_visible()) {
        publish();
    }
}

void TestCubeOverlay::publish() {
    if (!subjects_initialized_) {
        return;
    }
    const auto refused = refusal();
    const bool busy = printer_.preparing();
    // Why it cannot print now outranks why the last try failed.
    const auto machine = printer_.machine_setup();
    const std::string message =
        busy ? std::string()
             : (refused != ToolpathRefusal::Ok ? refusal_message(refused, machine.macros)
                                               : error_text_);
    lv_subject_set_string(&message_, message.c_str());
    lv_subject_set_int(&has_error_, message.empty() ? 0 : 1);
    lv_subject_set_int(&refusal_, static_cast<int>(refused));
    lv_subject_set_int(&busy_, busy ? 1 : 0);
    lv_subject_set_string(&primary_, busy ? lv_tr("Preparing the print") : lv_tr("Print the cube"));

    lv_subject_set_int(&preset_, printer_.preset());
    const auto lane = printer_.lane();
    if (lane) {
        lv_subject_set_string(&lane_text_, FilamentMapper::format_slot_label(*lane).c_str());
        lv_subject_set_int(&lane_color_, static_cast<int>(lane->color_rgb));
    }
    lv_subject_set_int(&has_lanes_, lane ? 1 : 0);

    std::string time;
    std::string filament;
    if (const auto asset = test_cube::toolpath_asset(printer_.nozzle_mm())) {
        if (*asset != info_asset_) {
            info_asset_ = *asset;
            info_ = toolpath::toolpath_info(test_cube::kModel, asset_path(*asset));
        }
        if (info_) {
            time = fmt::format(fmt::runtime(lv_tr("about {} min")), (info_->seconds + 59) / 60);
            const double filament_mm =
                info_->filament_mm * machine.flow_ratio / toolpath::kSlicedFlowRatio;
            filament = fmt::format("{:.1f} m", filament_mm / 1000.0);
            const float grams = filament::file_weight_g(0.0, filament_mm, printer_.material());
            if (grams > 0.0f) {
                filament += fmt::format(" · {:.0f} g", grams);
            }
        }
    }
    lv_subject_set_string(&time_, time.c_str());
    lv_subject_set_string(&filament_, filament.c_str());
    lv_subject_set_string(&flow_, flow_ratio::ratio_text(machine.flow_ratio).c_str());
    lv_subject_set_string(&heat_, fmt::format(fmt::runtime(lv_tr("heats to {}")),
                                              units::format_display_temp(machine.nozzle_temp))
                                      .c_str());
}

void open_test_cube_overlay() {
    get_test_cube_overlay().show(lv_screen_active());
}

} // namespace helix::ui
