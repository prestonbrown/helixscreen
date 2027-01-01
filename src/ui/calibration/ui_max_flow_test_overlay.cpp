// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_max_flow_test_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "filament_database.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "preset_materials.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kRunDbKey = "max_flow_test";
/// The numbers and the prime line print no faster than this.
constexpr double kSafeFlowMm3S = 8.0;

tuning::GeneratedPrint with_safe_flow(tuning::GeneratedPrint p, const std::vector<double>& flows) {
    p.safe_flow_mm3_s = flows.empty() ? kSafeFlowMm3S : std::min(kSafeFlowMm3S, flows.front());
    return p;
}

/// The most a patch can be asked for on this printer.
double highest_flow(const tuning::GeneratedPrint& p) {
    return std::clamp(flow_test::flow_ceiling(p, p.max_velocity_mm_s), 2.0,
                      static_cast<double>(max_flow::kMaxSettableMm3S));
}

std::optional<tuning::PrintPlan> plan_print(const tuning::GeneratedPrint& print,
                                            const std::vector<double>& flows) {
    const auto p = with_safe_flow(print, flows);
    const auto patches = flow_test::layout(p, flows);
    if (!patches || flows.back() > highest_flow(p)) {
        return std::nullopt;
    }
    return tuning::PrintPlan{flow_test::estimate_print_seconds(p, *patches),
                             flow_test::filament_mm(p, *patches),
                             flow_test::first_patch_seconds(p, *patches)};
}

std::string generate(const tuning::GeneratedPrint& print, const std::vector<double>& flows) {
    const auto p = with_safe_flow(print, flows);
    const auto patches = flow_test::layout(p, flows);
    return patches ? flow_test::generate_gcode(p, *patches) : std::string();
}

} // namespace

MaxFlowTestOverlay& get_max_flow_test_overlay() {
    return lazy_global<MaxFlowTestOverlay>("MaxFlowTestOverlay");
}

MaxFlowTestOverlay::MaxFlowTestOverlay()
    : LabeledTestOverlay({"[MaxFlowTest]", "flow_test", kRunDbKey, "flows", 1, flow_test::kPatches,
                          [](double v) { return max_flow::is_settable(v); },
                          flow_test::upload_filename(), "; label ", plan_print, generate}) {}

void MaxFlowTestOverlay::init_test_subjects() {
    UI_MANAGED_SUBJECT_INT(picked_subject_, -1, "flow_test_picked", subjects_);
    UI_MANAGED_SUBJECT_INT(count_, 0, "flow_test_count", subjects_);
    UI_MANAGED_SUBJECT_INT(no_fine_, 1, "flow_test_no_fine", subjects_);
    UI_MANAGED_SUBJECT_STRING(save_text_, save_buf_, "", "flow_test_save_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(note_, note_buf_, "", "flow_test_note", subjects_);
    UI_MANAGED_SUBJECT_STRING(covers_, covers_buf_, "", "flow_test_covers", subjects_);
    UI_MANAGED_SUBJECT_INT(has_covers_, 0, "flow_test_has_covers", subjects_);
    for (int i = 0; i < flow_test::kPatches; ++i) {
        const std::string name = "flow_test_patch_" + std::to_string(i);
        UI_MANAGED_SUBJECT_STRING_N(patch_[static_cast<size_t>(i)], patch_buf_[i],
                                    sizeof(patch_buf_[i]), "", name.c_str(), subjects_);
    }
    StaticSubjectRegistry::instance().register_deinit("MaxFlowTestOverlay", []() {
        if (auto* self = lazy_global_if_exists<MaxFlowTestOverlay>()) {
            self->deinit_subjects();
        }
    });
}

void MaxFlowTestOverlay::register_callbacks() {
    LabeledTestOverlay::register_callbacks();
    register_xml_callbacks({
        {"on_flow_test_patch",
         [](lv_event_t* e) { get_max_flow_test_overlay().pick(event_user_int(e).value_or(-1)); }},
        {"on_flow_test_fine", [](lv_event_t*) { get_max_flow_test_overlay().print_fine(); }},
        {"on_flow_test_save", [](lv_event_t*) { get_max_flow_test_overlay().save(); }},
    });
}

// The range

double MaxFlowTestOverlay::ceiling() const {
    return highest_flow(params());
}

tuning::ValueRange MaxFlowTestOverlay::clamped(tuning::ValueRange range) const {
    return flow_test::clamped(range, ceiling());
}

max_flow::Limit MaxFlowTestOverlay::expected_limit() const {
    const auto limit = flow_limit();
    switch (limit.source) {
    case max_flow::Source::User:
    case max_flow::Source::Product:
    case max_flow::Source::Hotend:
        return limit;
    case max_flow::Source::Type:
    case max_flow::Source::Family:
    case max_flow::Source::None:
        break;
    }
    // The printer's limits are for a 0.4 mm nozzle; a finer one melts well under them.
    if (params().nozzle_diameter_mm < 0.39) {
        return limit;
    }
    const float printers = filament::printer_max_flow(
        get_printer_state().profile_state().printer_type(), printer_.material());
    if (printers <= 0.0f) {
        return limit;
    }
    max_flow::MaterialInputs of_printer;
    of_printer.type = printers;
    return max_flow::resolve(of_printer,
                             max_flow::hotend_cap(std::max(0, printer_.machine_setup().tool)));
}

tuning::ValueRange MaxFlowTestOverlay::default_range() const {
    const auto limit = expected_limit();
    const bool own =
        limit.source == max_flow::Source::User || limit.source == max_flow::Source::Hotend;
    // The last test ended before the hotend did: only higher flows have anything left to show.
    if (limit.source == max_flow::Source::User && can_test_above() && run_is_this_hotend() &&
        std::fabs(run_.values.back() - static_cast<double>(limit.mm3_s)) < 0.05) {
        const auto tested = saved_materials();
        if (std::find(tested.begin(), tested.end(), printer_.material()) != tested.end()) {
            return clamped(flow_test::range_above(limit.mm3_s));
        }
    }
    return clamped(flow_test::range_around(
        limit.known() ? static_cast<double>(limit.mm3_s) : kUnknownLimitMm3S, own));
}

std::vector<double> MaxFlowTestOverlay::values_over(const tuning::ValueRange& range) const {
    return flow_test::flows_over(range);
}

double MaxFlowTestOverlay::stepped(double value, int steps) const {
    return value + steps * (value + std::min(steps, 0) < 10.0 ? 0.5 : 1.0);
}

LabeledTestOverlay::Typing MaxFlowTestOverlay::typing(End end) const {
    const double top = ceiling();
    return end == End::Low ? Typing{1.0, top / flow_test::kMinReach, 1, "mm³/s"}
                           : Typing{range().low * flow_test::kMinReach, top, 1, "mm³/s"};
}

std::string MaxFlowTestOverlay::value_label(double value) const {
    return max_flow::flow_label(static_cast<float>(value));
}

std::string MaxFlowTestOverlay::source_text() const {
    switch (expected_limit().source) {
    case max_flow::Source::User:
        return lv_tr("Around your saved limit");
    case max_flow::Source::Product:
    case max_flow::Source::Type:
    case max_flow::Source::Family:
        return lv_tr("Around OrcaSlicer's limit for this material");
    case max_flow::Source::Hotend:
        return lv_tr("Around your toolhead's limit");
    case max_flow::Source::None:
        break;
    }
    return lv_tr("A careful guess: no limit is known");
}

// The print

const char* MaxFlowTestOverlay::confirm_title() const {
    return lv_tr("Print the max flow test?");
}

const char* MaxFlowTestOverlay::confirm_message() const {
    return lv_tr("Clear the bed first. The extruder may click on the last patches.");
}

std::string MaxFlowTestOverlay::cut_short_text() const {
    return lv_tr("The print ended before any layer was printed. Nothing was changed.");
}

std::vector<double> MaxFlowTestOverlay::next_flows() const {
    const auto next = static_cast<size_t>(picked_ + 1);
    return picked_ >= 0 && next < run_.values.size() && run_.values[next] <= ceiling() &&
                   run_is_this_hotend()
               ? flow_test::flows_over({run_.values[next - 1], run_.values[next]})
               : std::vector<double>{};
}

void MaxFlowTestOverlay::print_fine() {
    const auto flows = next_flows();
    if (flows.empty()) {
        return;
    }
    if (printer_.material() != run_.material) {
        set_error(
            fmt::format(fmt::runtime(lv_tr("This result is for {}. Pick that filament first.")),
                        run_.material));
        to_setup();
        return;
    }
    to_setup(); // which shows why a print did not start
    confirm(flows);
}

// The pick

bool MaxFlowTestOverlay::can_test_above() const {
    return !run_.values.empty() && run_.values.back() + 0.05 < ceiling();
}

void MaxFlowTestOverlay::print_again() {
    if (can_test_above() && run_is_this_hotend() && picked_ >= 0 &&
        picked_ == static_cast<int>(run_.values.size()) - 1 &&
        printer_.material() == run_.material) {
        own_range_ = clamped(flow_test::range_above(run_.values.back()));
    }
    to_setup();
}

void MaxFlowTestOverlay::pick(int patch) {
    if (patch >= 0 && patch < static_cast<int>(run_.values.size())) {
        picked_ = patch;
        publish();
    }
}

bool MaxFlowTestOverlay::save_limit(const std::string& material, float mm3_s) {
    auto& settings = MaterialSettingsManager::instance();
    const auto* stored = settings.get_override(material);
    filament::MaterialOverride edited = stored ? *stored : filament::MaterialOverride{};
    edited.max_flow_mm3_s = mm3_s;
    settings.set_override(material, edited);
    const auto* now = settings.get_override(material);
    return now && now->max_flow_mm3_s == mm3_s;
}

std::vector<std::string> MaxFlowTestOverlay::saved_materials() const {
    const auto known = filament::find_material(run_.material);
    const std::string material = known ? std::string(known->name) : run_.material;
    return run_.from_button ? presets::button_materials(material)
                            : std::vector<std::string>{material};
}

std::string MaxFlowTestOverlay::covers_text(float mm3_s) const {
    const auto materials = saved_materials();
    if (materials.size() < 2) {
        return {};
    }
    std::string names;
    std::string replaced;
    for (const auto& name : materials) {
        names += (names.empty() ? "" : ", ") + name;
        const auto* stored = MaterialSettingsManager::instance().get_override(name);
        const float own = stored ? stored->max_flow_mm3_s.value_or(0.0f) : 0.0f;
        if (own > 0.0f && std::fabs(own - mm3_s) >= 0.05f) {
            replaced += " " + fmt::format(fmt::runtime(lv_tr("Replaces {} for {}.")),
                                          max_flow::flow_label(own), name);
        }
    }
    return fmt::format(fmt::runtime(lv_tr("Saves for {}.")), names) + replaced;
}

void MaxFlowTestOverlay::save() {
    if (picked_ < 0 || picked_ >= static_cast<int>(run_.values.size())) {
        return;
    }
    const auto flow = static_cast<float>(run_.values[static_cast<size_t>(picked_)]);
    const auto materials = saved_materials();
    const std::string& material = materials.front();
    std::string saved_for;
    for (const auto& name : materials) {
        if (!save_limit(name, flow)) {
            ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not save the limit."),
                                          6000);
            return;
        }
        saved_for += (saved_for.empty() ? "" : "/") + name;
    }
    const std::string label = max_flow::flow_label(flow);
    spdlog::info("[MaxFlowTest] {} saved for {}", label, saved_for);
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        calibration::CalibrationHistory::instance().record(
            *api, "max_flow", fmt::format("{} {}", saved_for, label),
            {{"material", material}, {"mm3_s", flow}});
    }
    const auto in_use = max_flow::limit_for(material, run_.catalog_id, run_.head);
    if (in_use.source == max_flow::Source::Hotend) {
        ToastManager::instance().show(
            ToastSeverity::WARNING,
            fmt::format(
                fmt::runtime(lv_tr("Saved, but your toolhead's own limit of {} still applies.")),
                max_flow::flow_label(in_use.mm3_s))
                .c_str(),
            6000);
    } else {
        ToastManager::instance().show(
            ToastSeverity::SUCCESS,
            fmt::format(fmt::runtime(lv_tr("{} max flow saved: {}")), saved_for, label).c_str(),
            3000);
    }
    close_on_setup();
}

// Publishing

void MaxFlowTestOverlay::publish_test() {
    const int count = static_cast<int>(run_.values.size());
    lv_subject_set_int(&count_, count);
    for (int i = 0; i < flow_test::kPatches; ++i) {
        const auto at = static_cast<size_t>(i);
        lv_subject_set_string(&patch_[at],
                              i < count ? flow_test::flow_text(run_.values[at]).c_str() : "");
    }
    lv_subject_set_int(&picked_subject_, picked_);
    lv_subject_set_int(&no_fine_, next_flows().empty() ? 1 : 0);
    std::string save = lv_tr("Save");
    std::string note;
    std::string covers;
    if (picked_ >= 0 && picked_ < count) {
        const auto flow = static_cast<float>(run_.values[static_cast<size_t>(picked_)]);
        save = fmt::format(fmt::runtime(lv_tr("Save {}")), max_flow::flow_label(flow));
        covers = covers_text(flow);
        if (!run_is_this_hotend()) {
            // Another nozzle printed it: it says nothing about what to print next.
        } else if (picked_ == count - 1 && !can_test_above()) {
            note =
                lv_tr("The highest patch is clean, and the test cannot go higher on this printer.");
        } else if (picked_ == count - 1) {
            note = lv_tr("The highest patch is clean, so the real limit may be higher. "
                         "Print again to test above it.");
        } else if (!next_flows().empty()) {
            note = lv_tr("Save it, or print finer steps up to the next patch.");
        } else {
            note = lv_tr("This is as fine as the test goes.");
        }
    }
    lv_subject_set_string(&save_text_, save.c_str());
    lv_subject_set_string(&note_, note.c_str());
    lv_subject_set_string(&covers_, covers.c_str());
    lv_subject_set_int(&has_covers_, covers.empty() ? 0 : 1);
}

void resume_max_flow_test(IMoonrakerAPI& api) {
    resume_labeled_print(api, kRunDbKey, lazy_global_if_exists<MaxFlowTestOverlay>(),
                         []() -> LabeledTestOverlay& { return get_max_flow_test_overlay(); });
}

void open_max_flow_test_overlay() {
    get_max_flow_test_overlay().open();
}

} // namespace helix::ui
