// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_save_runner.h"

#include "ams_backend.h"
#include "ams_skew_support.h"
#include "ams_state.h"
#include "app_globals.h"
#include "filament_op_heater.h"
#include "i_moonraker_api.h"
#include "klipper_config_includes.h"
#include "moonraker_types.h"
#include "print_area.h"
#include "print_job_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cmath>
#include <memory>
#include <mutex>
#include <set>

#include "hv/json.hpp"

namespace helix::ui {

using nlohmann::json;
using skew_save::Refusal;

namespace {

constexpr const char* kLogTag = "[SkewSave]";

std::string skew_amount(double skew) {
    return fmt::format(fmt::runtime(lv_tr("{:.2f} mm per 100 mm")), std::fabs(skew * 100.0));
}

/// Where in its macro @p edit's line goes.
std::string add_place(const skew_save::MacroEdit& edit) {
    if (edit.at_start) {
        return fmt::format(fmt::runtime(lv_tr("{}, add at the start:")), edit.macro);
    }
    if (edit.at_end) {
        return fmt::format(fmt::runtime(lv_tr("{}, add at the end:")), edit.macro);
    }
    return fmt::format(fmt::runtime(lv_tr("{}, add after the line \"{}\":")), edit.macro,
                       edit.previous);
}

void add_block(std::string& text, const std::string& head, const std::vector<std::string>& lines) {
    if (!text.empty()) {
        text += "\n\n";
    }
    text += head;
    for (const auto& line : lines) {
        text += "\n    " + line;
    }
}

/// The config and macro lines that save @p skew, for the user to type in.
std::string by_hand_text(const std::vector<skew_save::HandLine>& lines, double skew) {
    std::vector<std::string> sections = skew_save::section_lines(skew);
    sections.erase(sections.begin()); // the blank line leading the first section
    std::string text;
    add_block(text, lv_tr("Add to printer.cfg:"), sections);
    for (const auto& hand : lines) {
        add_block(
            text,
            fmt::format(fmt::runtime(hand.at_top ? lv_tr("{}, add as its first line:")
                                                 : lv_tr("{}, add before it starts printing:")),
                        hand.macro),
            {hand.line});
    }
    return text;
}

std::optional<skew_save::BedLimits> bed_limits(const PrinterState& state) {
    const auto area = tuning::print_area_of(state);
    const AxisBounds machine = state.motion_state().get_axis_bounds();
    const AxisBounds gcode = state.motion_state().get_gcode_axis_bounds();
    if (!area || !machine.has_x || !machine.has_y) {
        return std::nullopt;
    }
    // Correction moves the toolhead, so the bed is taken in the toolhead's coordinates.
    const float dx = machine.x_min - gcode.x_min;
    const float dy = machine.y_min - gcode.y_min;
    return skew_save::BedLimits{
        {area->x_min + dx, area->x_max + dx, area->y_min + dy, area->y_max + dy},
        {machine.x_min, machine.x_max, machine.y_min, machine.y_max}};
}

/// One answer per filament system; none without one.
std::vector<ams::SkewSupport> filament_answers() {
    std::vector<ams::SkewSupport> answers;
    if (const AmsBackend* backend = AmsState::instance().get_backend()) {
        const auto* skew = backend->as<helix::ISkewSupport>();
        answers.push_back(skew ? skew->skew_support() : ams::SkewSupport{});
    }
    return answers;
}

} // namespace

std::string skew_save_preview_text(const skew_save::Plan& plan) {
    const bool removing = !plan.skew.has_value();
    std::string text = lv_tr("Klipper restarts once.");

    if (!removing && !plan.fit.fits()) {
        std::vector<std::string> past;
        if (plan.fit.missing_low_mm > 0) {
            past.push_back(fmt::format(fmt::runtime(lv_tr("{:.2f} mm below the X minimum")),
                                       plan.fit.missing_low_mm));
        }
        if (plan.fit.missing_high_mm > 0) {
            past.push_back(fmt::format(fmt::runtime(lv_tr("{:.2f} mm above the X maximum")),
                                       plan.fit.missing_high_mm));
        }
        add_block(text, lv_tr("The corners do not fit. Correction needs more X travel:"), past);
        text +=
            std::string("\n") + lv_tr("A print that reaches such a corner stops with an error.");
    }

    for (const auto& edit : plan.macros) {
        if (edit.removed) {
            add_block(text, fmt::format(fmt::runtime(lv_tr("{}, remove:")), edit.macro),
                      {edit.line});
        } else if (!edit.replaces.empty()) {
            add_block(text, fmt::format(fmt::runtime(lv_tr("{}, replace:")), edit.macro),
                      {edit.replaces});
            text += std::string("\n") + lv_tr("with:") + "\n    " + edit.line;
        } else {
            add_block(text, add_place(edit), {edit.line});
        }
    }

    if (!plan.lines_added.empty()) {
        add_block(text, lv_tr("Add to printer.cfg:"), plan.lines_added);
    }
    if (!plan.lines_removed.empty()) {
        add_block(text, lv_tr("Remove from printer.cfg:"), plan.lines_removed);
    }
    for (const auto& value : plan.values) {
        // A new section's values are among the lines above.
        bool listed = false;
        for (const auto& section : plan.sections_added) {
            listed |= section == value.section;
        }
        if (listed) {
            continue;
        }
        add_block(text, fmt::format("{}, [{}]:", value.file, value.section),
                  {value.from.empty()
                       ? fmt::format(fmt::runtime(lv_tr("{}: new, {}")), value.key, value.to)
                       : fmt::format(fmt::runtime(lv_tr("{}: {} becomes {}")), value.key,
                                     value.from, value.to)});
    }
    for (const auto& macro : plan.other_macros) {
        text += "\n\n" + fmt::format(fmt::runtime(lv_tr("{} gets no line. A file sliced to call "
                                                        "it prints without this change.")),
                                     macro);
    }
    return text;
}

std::string skew_save_refusal_text(const skew_save::Outcome& outcome, double skew, bool removing) {
    std::string text;
    const bool by_hand = !outcome.by_hand.empty();
    switch (outcome.refusal) {
    case Refusal::None:
        break;
    case Refusal::ImplausibleSkew:
        text = lv_tr("This skew is too large to be real. Measure the ring again.");
        break;
    case Refusal::UnsavedResults:
        text = lv_tr("Calibration results are waiting to be saved, and a restart would drop "
                     "them. Run SAVE_CONFIG, then try again.");
        break;
    case Refusal::FilamentSystem:
        text = lv_tr("The filament system is not known to cope with skew correction, so nothing "
                     "was saved.");
        text += "\n\n" + fmt::format(fmt::runtime(lv_tr("Measured skew: {}")), skew_amount(skew));
        break;
    case Refusal::NoConfig:
        text = lv_tr("printer.cfg could not be read. Check the config folder, then try again.");
        break;
    case Refusal::NoStartMacro:
        text = lv_tr("No start macro was found. Add these lines yourself.");
        break;
    case Refusal::NoEndMacro:
        text = lv_tr("No end macro was found. Add these lines yourself.");
        break;
    case Refusal::NoCancelMacro:
        text = lv_tr("No cancel macro was found. Add these lines yourself.");
        break;
    case Refusal::NotEditable:
        if (removing) {
            text = fmt::format(fmt::runtime(lv_tr("{} cannot be changed from here. Remove the "
                                                  "lines marked HelixScreen yourself.")),
                               outcome.detail);
        } else if (by_hand) {
            text = fmt::format(
                fmt::runtime(lv_tr("{} cannot be changed from here. Add these lines yourself.")),
                outcome.detail);
        } else {
            text = fmt::format(fmt::runtime(lv_tr("{} cannot be changed from here. Set it by "
                                                  "hand, then try again.")),
                               outcome.detail);
        }
        break;
    case Refusal::Conflict:
        text = fmt::format(fmt::runtime(lv_tr("A macro already sets a skew of its own. Remove "
                                              "that line, then try again.\n\n{}")),
                           outcome.detail);
        break;
    }
    if (by_hand) {
        text += "\n\n" + by_hand_text(outcome.by_hand, skew);
    }
    return text;
}

SkewSaveRunner::SkewSaveRunner(PrinterState& state, std::function<void()> on_change)
    : state_(state), on_change_(std::move(on_change)) {}

SkewSaveRunner::~SkewSaveRunner() {
    lifetime_.invalidate();
    if (subjects_initialized_) {
        subjects_initialized_ = false;
        subjects_.deinit_all();
    }
}

void SkewSaveRunner::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(busy_, 0, "skew_ring_save_busy", subjects_);
    UI_MANAGED_SUBJECT_INT(has_saved_, 0, "skew_ring_has_saved", subjects_);
    UI_MANAGED_SUBJECT_STRING(body_, body_buf_, "", "skew_ring_save_body", subjects_);
    UI_MANAGED_SUBJECT_STRING(saved_text_, saved_buf_, "", "skew_ring_saved_text", subjects_);
    subjects_initialized_ = true;
}

void SkewSaveRunner::show(SkewSavePage page, const std::string& heading, const std::string& body) {
    page_ = page;
    heading_ = heading;
    if (subjects_initialized_) {
        lv_subject_set_string(&body_, body.c_str());
        lv_subject_set_int(&busy_, page == SkewSavePage::Reading || page == SkewSavePage::Applying);
    }
    on_change_();
}

void SkewSaveRunner::read(Reader done) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !printer_reachable(state_)) {
        done(std::nullopt);
        return;
    }
    struct ReadOnly {
        std::mutex mutex;
        std::set<std::string> paths;
    };
    auto read_only = std::make_shared<ReadOnly>();
    auto seen = [read_only](const std::string& path, const FileInfo& info) {
        // A listing that says nothing about permissions locks nothing.
        if (!info.permissions.empty() && info.permissions.find('w') == std::string::npos) {
            std::lock_guard<std::mutex> lock(read_only->mutex);
            read_only->paths.insert(path);
        }
    };
    auto loaded = lifetime_.bg_cb(
        "SkewSaveRunner::files",
        [this, api, read_only, done](const std::set<std::string>&,
                                     const std::map<std::string, std::string>& files) {
            if (get_moonraker_api() != api) {
                done(std::nullopt);
                return;
            }
            skew_save::PrinterConfig config;
            config.files = files;
            {
                std::lock_guard<std::mutex> lock(read_only->mutex);
                config.read_only = read_only->paths;
            }
            const auto& macros = state_.get_discovery().macros();
            config.loaded_macros.assign(macros.begin(), macros.end());
            api->advanced().get_save_config_pending_items(
                lifetime_.bg_cb("SkewSaveRunner::pending",
                                [done, config](const json& items) {
                                    auto complete = config;
                                    complete.save_config_pending =
                                        items.is_object() && !items.empty();
                                    done(std::move(complete));
                                }),
                lifetime_.bg_cb(
                    "SkewSaveRunner::pending_failed", [done](const MoonrakerError& err) {
                        spdlog::warn("{} Staged values unknown: {}", kLogTag, err.message);
                        done(std::nullopt);
                    }));
        });
    auto failed = lifetime_.bg_cb("SkewSaveRunner::read_failed", [done](const std::string& error) {
        spdlog::warn("{} Could not read the config: {}", kLogTag, error);
        done(std::nullopt);
    });
    system::walk_include_graph("printer.cfg", system::api_config_list(*api, ".cfg", seen),
                               system::api_config_download(*api), loaded, failed);
}

void SkewSaveRunner::begin_save(double skew) {
    begin(false, skew);
}

void SkewSaveRunner::begin_remove() {
    begin(true, 0.0);
}

void SkewSaveRunner::begin(bool removing, double skew) {
    if (page_ == SkewSavePage::Applying) {
        return;
    }
    removing_ = removing;
    skew_ = skew;
    plan_.reset();
    const uint64_t gen = ++flow_gen_;
    show(SkewSavePage::Reading, lv_tr("Reading the config"), "");
    read([this, gen](std::optional<skew_save::PrinterConfig> config) {
        if (gen != flow_gen_) {
            return;
        }
        if (!config) {
            show(SkewSavePage::Refused, lv_tr("Nothing was changed"),
                 lv_tr("The config could not be read from the printer. Check the connection, "
                       "then try again."));
            return;
        }
        on_config(*config);
    });
}

void SkewSaveRunner::on_config(const skew_save::PrinterConfig& config) {
    skew_save::Outcome outcome;
    if (removing_) {
        outcome = skew_save::remove(config);
    } else {
        const auto limits = bed_limits(state_);
        if (!limits) {
            show(SkewSavePage::Refused, lv_tr("Nothing was changed"),
                 lv_tr("The printer has not reported its bed size yet. Try again in a moment."));
            return;
        }
        outcome = skew_save::plan(config, skew_, *limits, filament_answers());
    }
    if (!outcome.plan) {
        spdlog::info("{} Refused ({}) {}", kLogTag, static_cast<int>(outcome.refusal),
                     outcome.detail);
        show(SkewSavePage::Refused, lv_tr("Nothing was changed"),
             skew_save_refusal_text(outcome, skew_, removing_));
        return;
    }
    if (!outcome.plan->needs_restart()) {
        show(SkewSavePage::Finished,
             removing_ ? lv_tr("Nothing to remove") : lv_tr("Already saved"),
             removing_ ? lv_tr("The config holds no skew saved from here.")
                       : lv_tr("The config already holds this skew. Nothing was changed."));
        return;
    }
    plan_ = std::move(outcome.plan);
    show(SkewSavePage::Preview, lv_tr("Check every change"), skew_save_preview_text(*plan_));
}

void SkewSaveRunner::confirm() {
    if (page_ != SkewSavePage::Preview || !plan_) {
        return;
    }
    apply();
}

void SkewSaveRunner::apply() {
    const auto refuse = [this](const char* why) {
        show(SkewSavePage::Finished, lv_tr("Nothing was changed"), why);
    };
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !printer_reachable(state_)) {
        refuse(lv_tr("No connection to the printer."));
        return;
    }
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        refuse(lv_tr("A print is running. Try again when it ends."));
        return;
    }
    show(SkewSavePage::Applying, removing_ ? lv_tr("Removing") : lv_tr("Saving"),
         lv_tr("Klipper restarts. This takes a moment."));
    // Asked again: a calibration may have staged values since the preview was read, and the
    // restart would drop them.
    api->advanced().get_save_config_pending_items(
        lifetime_.bg_cb(
            "SkewSaveRunner::apply",
            [this, api](const json& items) {
                if (get_moonraker_api() != api) {
                    show(SkewSavePage::Finished, lv_tr("Nothing was changed"),
                         lv_tr("The printer changed."));
                    return;
                }
                if (items.is_object() && !items.empty()) {
                    skew_save::Outcome staged;
                    staged.refusal = Refusal::UnsavedResults;
                    show(SkewSavePage::Finished, lv_tr("Nothing was changed"),
                         skew_save_refusal_text(staged, skew_, removing_));
                    return;
                }
                const bool sent =
                    applier_.apply(*api, skew_save::as_change(*plan_),
                                   [this](const settings_apply::Result& r) { on_applied(r); });
                if (!sent) {
                    show(SkewSavePage::Finished, lv_tr("Nothing was changed"),
                         lv_tr("Another change is still being saved. Try again in a moment."));
                }
            }),
        lifetime_.bg_cb("SkewSaveRunner::apply_failed", [this](const MoonrakerError& err) {
            spdlog::warn("{} Staged values unknown: {}", kLogTag, err.message);
            show(SkewSavePage::Finished, lv_tr("Nothing was changed"),
                 lv_tr("Could not check for unsaved calibration results. Try again."));
        }));
}

void SkewSaveRunner::on_applied(const settings_apply::Result& result) {
    using settings_apply::Outcome;
    switch (result.outcome) {
    case Outcome::Applied:
        show(SkewSavePage::Finished, removing_ ? lv_tr("Removed") : lv_tr("Saved"),
             removing_ ? lv_tr("Klipper restarted without skew correction.")
                       : lv_tr("Klipper restarted. Prints now run with skew correction."));
        break;
    case Outcome::SavedForNextRestart:
        show(SkewSavePage::Finished, removing_ ? lv_tr("Removed") : lv_tr("Saved"),
             lv_tr(settings_apply::saved_for_next_restart_message()));
        break;
    case Outcome::Failed:
    case Outcome::NeedsRestart:
        spdlog::warn("{} Not applied: {}", kLogTag, result.error);
        show(SkewSavePage::Finished, removing_ ? lv_tr("Not removed") : lv_tr("Not saved"),
             result.error);
        break;
    }
    refresh_saved();
}

void SkewSaveRunner::close() {
    if (page_ == SkewSavePage::Applying) {
        return;
    }
    ++flow_gen_;
    plan_.reset();
    page_ = SkewSavePage::Closed;
}

void SkewSaveRunner::refresh_saved() {
    const uint64_t gen = ++saved_gen_;
    read([this, gen](std::optional<skew_save::PrinterConfig> config) {
        if (gen != saved_gen_ || !config || !subjects_initialized_) {
            return;
        }
        const auto saved = skew_save::saved_skew(*config);
        lv_subject_set_string(
            &saved_text_,
            saved ? fmt::format(fmt::runtime(lv_tr("Saved skew: {}")), skew_amount(*saved)).c_str()
                  : "");
        lv_subject_set_int(&has_saved_, saved ? 1 : 0);
    });
}

void SkewSaveRunner::forget_saved() {
    ++saved_gen_;
    if (subjects_initialized_) {
        lv_subject_set_int(&has_saved_, 0);
    }
}

} // namespace helix::ui
