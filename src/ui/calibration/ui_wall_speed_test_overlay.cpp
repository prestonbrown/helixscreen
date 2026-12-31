// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wall_speed_test_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "i_moonraker_api.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <ctime>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kDbNamespace = "helix-screen";
/// The result slicer profiles read; the run waiting for a pick has its own key.
constexpr const char* kResultDbKey = "wall_speed_test";
constexpr const char* kRunDbKey = "wall_speed_run";
constexpr double kStepMmS = 5.0;
/// The first layer and the prime line print within this.
constexpr double kSafeFlowMm3S = 8.0;

tuning::GeneratedPrint with_safe_flow(tuning::GeneratedPrint p) {
    p.safe_flow_mm3_s = std::min(kSafeFlowMm3S, p.max_flow_mm3_s);
    return p;
}

std::optional<tuning::PrintPlan> plan_print(const tuning::GeneratedPrint& p,
                                            const std::vector<double>& speeds) {
    return wall_test::plan(with_safe_flow(p), speeds);
}

std::string generate(const tuning::GeneratedPrint& p, const std::vector<double>& speeds) {
    return wall_test::generate_gcode(with_safe_flow(p), speeds);
}

std::string last_result_text(const wall_test::Result& r) {
    return r.best ? fmt::format(fmt::runtime(lv_tr("Last result: {} is clean")),
                                max_flow::speed_label(static_cast<float>(*r.best)))
                  : std::string(lv_tr("Last result: no clean speed"));
}

} // namespace

WallSpeedTestOverlay& get_wall_speed_test_overlay() {
    return lazy_global<WallSpeedTestOverlay>("WallSpeedTestOverlay");
}

WallSpeedTestOverlay::WallSpeedTestOverlay()
    : LabeledTestOverlay({"[WallSpeedTest]", "wall_test", kRunDbKey, "speeds", wall_test::kBands,
                          wall_test::kBands, wall_test::is_plausible, wall_test::upload_filename(),
                          "; band ", plan_print, generate}) {}

void WallSpeedTestOverlay::init_test_subjects() {
    UI_MANAGED_SUBJECT_INT(any_clean_, 0, "wall_test_any_clean", subjects_);
    UI_MANAGED_SUBJECT_INT(unmarked_, 1, "wall_test_unmarked", subjects_);
    UI_MANAGED_SUBJECT_INT(has_best_, 0, "wall_test_has_best", subjects_);
    UI_MANAGED_SUBJECT_INT(has_last_, 0, "wall_test_has_last", subjects_);
    UI_MANAGED_SUBJECT_STRING(save_text_, save_buf_, "", "wall_test_save_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(last_, last_buf_, "", "wall_test_last", subjects_);
    for (int i = 0; i < wall_test::kBands; ++i) {
        const auto at = static_cast<size_t>(i);
        const std::string label = "wall_test_band_" + std::to_string(i);
        const std::string clean = "wall_test_clean_" + std::to_string(i);
        UI_MANAGED_SUBJECT_STRING_N(band_[at], band_buf_[i], sizeof(band_buf_[i]), "",
                                    label.c_str(), subjects_);
        UI_MANAGED_SUBJECT_INT(band_clean_[at], 0, clean.c_str(), subjects_);
    }
    StaticSubjectRegistry::instance().register_deinit("WallSpeedTestOverlay", []() {
        if (auto* self = lazy_global_if_exists<WallSpeedTestOverlay>()) {
            self->deinit_subjects();
        }
    });
}

void WallSpeedTestOverlay::register_callbacks() {
    LabeledTestOverlay::register_callbacks();
    register_xml_callbacks({
        {"on_wall_test_band",
         [](lv_event_t* e) {
             get_wall_speed_test_overlay().toggle(event_user_int(e).value_or(-1));
         }},
        {"on_wall_test_clear", [](lv_event_t*) { get_wall_speed_test_overlay().clear_marks(); }},
        {"on_wall_test_save", [](lv_event_t*) { get_wall_speed_test_overlay().save(); }},
    });
}

void WallSpeedTestOverlay::before_show() {
    load_result();
    LabeledTestOverlay::before_show();
}

// The range

tuning::ValueRange WallSpeedTestOverlay::clamped(tuning::ValueRange range) const {
    return wall_test::clamped(range, wall_test::speed_ceiling(params()).speed);
}

tuning::ValueRange WallSpeedTestOverlay::default_range() const {
    return clamped(wall_test::kDefaultRange);
}

std::vector<double> WallSpeedTestOverlay::values_over(const tuning::ValueRange& range) const {
    return wall_test::speeds_over(range);
}

double WallSpeedTestOverlay::stepped(double value, int steps) const {
    return value + steps * kStepMmS;
}

LabeledTestOverlay::Typing WallSpeedTestOverlay::typing(End end) const {
    const double top = wall_test::speed_ceiling(params()).speed;
    const double span = wall_test::kMinSpanMmS;
    return end == End::Low ? Typing{wall_test::kSlowestMmS,
                                    std::max(wall_test::kSlowestMmS, top - span), false, "mm/s"}
                           : Typing{std::min(top, range().low + span), top, false, "mm/s"};
}

std::string WallSpeedTestOverlay::value_label(double value) const {
    return max_flow::speed_label(static_cast<float>(value));
}

std::string WallSpeedTestOverlay::source_text() const {
    const auto ceiling = wall_test::speed_ceiling(params());
    if (ceiling.speed >= wall_test::kDefaultRange.high) {
        return lv_tr("The usual speeds for outer walls");
    }
    switch (ceiling.cause) {
    case wall_test::Ceiling::Cause::Flow:
        return lv_tr("Up to this filament's max flow");
    case wall_test::Ceiling::Cause::Velocity:
        return lv_tr("Up to the printer's top speed");
    case wall_test::Ceiling::Cause::Acceleration:
        break;
    }
    return lv_tr("Up to what the printer's acceleration reaches");
}

// The print

const char* WallSpeedTestOverlay::confirm_title() const {
    return lv_tr("Print the wall speed test?");
}

const char* WallSpeedTestOverlay::confirm_message() const {
    return lv_tr("Clear the bed first.");
}

std::string WallSpeedTestOverlay::no_plan_text() const {
    if (!values_over(range()).empty()) {
        return LabeledTestOverlay::no_plan_text();
    }
    return wall_test::speed_ceiling(params()).cause == wall_test::Ceiling::Cause::Flow
               ? lv_tr("This filament's max flow is too low for the test.")
               : lv_tr("The printer's speed limits are too low for the test.");
}

std::string WallSpeedTestOverlay::cut_short_text() const {
    return lv_tr("The print did not finish, so there is nothing to judge.");
}

// The pick

void WallSpeedTestOverlay::toggle(int band) {
    if (band >= 0 && band < static_cast<int>(run_.values.size())) {
        const auto at = static_cast<size_t>(band);
        if (!best_band_) {
            best_band_ = at;
            clean_[at] = true;
        } else if (*best_band_ == at) {
            best_band_.reset();
        } else {
            clean_[at] = !clean_[at];
        }
        publish();
    }
}

void WallSpeedTestOverlay::clear_marks() {
    on_new_run();
    publish();
}

wall_test::Result WallSpeedTestOverlay::result() const {
    auto r = wall_test::judge(run_.values, clean_, best_band_);
    r.material = run_.material;
    r.date = calibration::iso_date(std::time(nullptr));
    return r;
}

void WallSpeedTestOverlay::save() {
    if (run_.values.empty()) {
        return;
    }
    if (std::count(clean_.begin(), clean_.end(), true) != 1) {
        store(result());
        return;
    }
    // Every band without a mark is stored as a speed to avoid.
    ConfirmOptions options;
    options.owner_token = object_lifetime_.token();
    modal_confirm(
        lv_tr("Only one band is marked"),
        lv_tr("The other speeds will be saved as ones to avoid. Mark every band you would "
              "accept."),
        ModalSeverity::Warning, lv_tr("Save anyway"),
        [this, marked = result()]() { store(marked); }, options);
}

void WallSpeedTestOverlay::store(const wall_test::Result& r) {
    const auto failed = [](const std::string& why) {
        spdlog::warn("[WallSpeedTest] Could not store the result: {}", why);
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not save the result."),
                                      6000);
    };
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        failed("no connection");
        return;
    }
    api->database_post_item(
        kDbNamespace, kResultDbKey, wall_test::to_json(r),
        object_lifetime_.bg_cb("WallSpeedTestOverlay::saved", [this, r]() { saved(r); }),
        object_lifetime_.bg_cb("WallSpeedTestOverlay::save_failed",
                               [failed](const MoonrakerError& err) { failed(err.message); }));
}

void WallSpeedTestOverlay::saved(const wall_test::Result& stored) {
    last_text_ = last_result_text(stored);
    const std::string best =
        stored.best ? max_flow::speed_label(static_cast<float>(*stored.best)) : std::string();
    spdlog::info("[WallSpeedTest] Saved for {}: best {}", stored.material,
                 best.empty() ? "none" : best);
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        calibration::CalibrationHistory::instance().record(*api, "wall_speed", best,
                                                           wall_test::to_json(stored));
    }
    ToastManager::instance().show(
        ToastSeverity::SUCCESS,
        best.empty() ? lv_tr("Saved. Try again with other speeds.")
                     : fmt::format(fmt::runtime(lv_tr("Wall speed saved: {}")), best).c_str(),
        3000);
    close_on_setup();
}

void WallSpeedTestOverlay::load_result() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    api->database_get_item(kDbNamespace, kResultDbKey,
                           object_lifetime_.bg_cb("WallSpeedTestOverlay::load_result",
                                                  [this](const nlohmann::json& doc) {
                                                      if (const auto r =
                                                              wall_test::from_json(doc)) {
                                                          last_text_ = last_result_text(*r);
                                                          publish();
                                                      }
                                                  }),
                           [](const MoonrakerError& err) {
                               spdlog::debug("[WallSpeedTest] No result stored: {}", err.message);
                           });
}

// Publishing

void WallSpeedTestOverlay::publish_test() {
    for (size_t i = 0; i < band_.size(); ++i) {
        const bool printed = i < run_.values.size();
        lv_subject_set_string(&band_[i],
                              printed ? fmt::format("{:.0f}", run_.values[i]).c_str() : "");
        const int mark = !printed || !clean_[i] ? 0 : best_band_ == i ? 2 : 1;
        lv_subject_set_int(&band_clean_[i], mark);
    }
    const auto best = wall_test::judge(run_.values, clean_, best_band_).best;
    const bool any = std::find(clean_.begin(), clean_.end(), true) != clean_.end();
    lv_subject_set_int(&any_clean_, any ? 1 : 0);
    lv_subject_set_int(&unmarked_, any ? 0 : 1);
    lv_subject_set_int(&has_best_, best ? 1 : 0);
    lv_subject_set_string(&save_text_,
                          best ? fmt::format(fmt::runtime(lv_tr("Save {}")),
                                             max_flow::speed_label(static_cast<float>(*best)))
                                     .c_str()
                               : lv_tr("Save"));
    lv_subject_set_string(&last_, last_text_.c_str());
    lv_subject_set_int(&has_last_, last_text_.empty() ? 0 : 1);
}

void resume_wall_speed_test(IMoonrakerAPI& api) {
    resume_labeled_print(api, kRunDbKey, lazy_global_if_exists<WallSpeedTestOverlay>(),
                         []() -> LabeledTestOverlay& { return get_wall_speed_test_overlay(); });
}

void open_wall_speed_test_overlay() {
    get_wall_speed_test_overlay().open();
}

} // namespace helix::ui
