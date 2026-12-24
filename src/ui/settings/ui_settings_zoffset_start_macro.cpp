// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_zoffset_start_macro.h"

#include "ui_callback_helpers.h"
#include "ui_nav.h"
#include "ui_settings_material_z_offset.h"

#include "app_globals.h"
#include "macro_edit_ui.h"
#include "material_z_offset.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix::settings {

namespace sm = material_zoffset::start_macro;

namespace {
constexpr const char* kLogTag = "ZOffsetStartMacro";
} // namespace

std::string zoffset_start_macro_reason(sm::Why why) {
    switch (why) {
    case sm::Why::None:
        return {};
    case sm::Why::NoConfig:
        return lv_tr("printer.cfg could not be read, so the start macro was not checked.");
    case sm::Why::NoMacro:
        return lv_tr("No PRINT_START or START_PRINT macro was found in the config.");
    case sm::Why::OutsideConfig:
        return lv_tr("The start macro is defined outside the config folder.");
    case sm::Why::ReadOnly:
        return lv_tr("The file with the start macro is read-only.");
    case sm::Why::StagedValues:
        return lv_tr("Calibration results are waiting to be saved. Run SAVE_CONFIG, then open "
                     "this page again.");
    case sm::Why::NoSafePlace:
        return lv_tr("The start macro has no spot HelixScreen can be sure of.");
    case sm::Why::OwnZOffset:
        return lv_tr("Your start macro already sets a Z offset.");
    }
    return {};
}

bool zoffset_start_macro_same_edit(const sm::Plan& previewed, const sm::Plan& now) {
    return previewed.kind == sm::Kind::Add && now.kind == sm::Kind::Add &&
           !previewed.files.empty() && now.files.size() == previewed.files.size() &&
           now.files.front().path == previewed.files.front().path &&
           now.files.front().before == previewed.files.front().before &&
           now.files.front().after == previewed.files.front().after;
}

std::pair<std::string, std::string>
zoffset_start_macro_result(const settings_apply::Result& result) {
    using Outcome = settings_apply::Outcome;
    if (result.outcome == Outcome::Applied) {
        return {lv_tr("Added"),
                lv_tr("Klipper restarted. PRINT_START now applies each material's offset.")};
    }
    if (result.outcome == Outcome::SavedForNextRestart) {
        return {lv_tr("Added"), lv_tr(settings_apply::saved_for_next_restart_message())};
    }
    return {lv_tr("Not added"), result.error};
}

std::string zoffset_start_macro_preview(const sm::Plan& plan) {
    std::string text =
        fmt::format(fmt::runtime(lv_tr("{} gets one line. Klipper restarts once, and the old "
                                       "file is restored if it does not come back.")),
                    plan.file);
    if (plan.edit) {
        // The mark after the line only tells a later read it is ours.
        const std::string& written = plan.edit->line;
        const std::string line = macro_edit::trimmed(
            written.substr(0, written.find(macro_edit::trimmed(sm::kLineMark))));
        helix::ui::add_text_block(
            text, fmt::format(fmt::runtime(lv_tr("{}, in the macro {}:")), plan.file, plan.macro),
            {"  " + plan.edit->previous, "+ " + line, "  " + plan.edit->next});
    }
    return text;
}

void ZOffsetStartMacroOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(page_subject_, 0, "zoffset_edit_page", subjects_);
    UI_MANAGED_SUBJECT_STRING(heading_subject_, heading_buf_, "", "zoffset_edit_heading",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(body_subject_, body_buf_, "", "zoffset_edit_body", subjects_);
}

void ZOffsetStartMacroOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_zoffset_edit_confirm",
         [](lv_event_t*) { get_zoffset_start_macro_overlay().confirm(); }},
        {"on_zoffset_edit_close", [](lv_event_t*) { helix::nav::go_back(); }},
    });
}

void ZOffsetStartMacroOverlay::show_page(Page page, const std::string& heading,
                                         const std::string& body) {
    page_ = page;
    lv_subject_set_int(&page_subject_, static_cast<int>(page));
    lv_subject_set_string(&heading_subject_, heading.c_str());
    lv_subject_set_string(&body_subject_, body.c_str());
}

void ZOffsetStartMacroOverlay::before_show() {
    if (page_ == Page::Applying) {
        return; // a restart is still under way; its result lands on this page
    }
    plan_.reset();
    const uint64_t gen = ++gen_;
    show_page(Page::Reading, lv_tr("Reading the config"), "");
    helix::ui::read_printer_config(get_printer_state(), lifetime_, kLogTag,
                                   [this, gen](std::optional<macro_edit::PrinterConfig> config) {
                                       if (gen == gen_) {
                                           on_config(std::move(config));
                                       }
                                   });
}

void ZOffsetStartMacroOverlay::on_config(std::optional<macro_edit::PrinterConfig> config) {
    if (!config) {
        show_page(Page::Done, lv_tr("Nothing was changed"),
                  lv_tr("The config could not be read from the printer. Check the connection, "
                        "then try again."));
        return;
    }
    plan_ =
        sm::plan(*config, material_zoffset::helper_call_macro(get_printer_state().get_discovery()),
                 kZOffsetMacroLine);
    switch (plan_->kind) {
    case sm::Kind::Add:
        show_page(Page::Preview, lv_tr("Check the change"), zoffset_start_macro_preview(*plan_));
        break;
    case sm::Kind::Calls:
        show_page(Page::Done, lv_tr("Already added"),
                  lv_tr("The start macro already calls the helper. Nothing was changed."));
        break;
    case sm::Kind::Managed:
    case sm::Kind::ByHand:
        show_page(Page::Done, lv_tr("Nothing was changed"),
                  zoffset_start_macro_reason(plan_->why) + "\n\n" + by_hand());
        break;
    }
}

std::string ZOffsetStartMacroOverlay::by_hand() const {
    std::string text;
    helix::ui::add_text_block(text,
                              lv_tr("Add this line to PRINT_START, after homing and probing and "
                                    "before your own mesh step:"),
                              {kZOffsetMacroLine});
    return text;
}

void ZOffsetStartMacroOverlay::finish_with(const std::string& heading, const std::string& why) {
    show_page(Page::Done, heading, why);
}

void ZOffsetStartMacroOverlay::confirm() {
    if (page_ != Page::Preview || !plan_ || plan_->kind != sm::Kind::Add) {
        return;
    }
    show_page(Page::Applying, lv_tr("Adding the line"),
              lv_tr("Klipper restarts. This takes a moment."));
    helix::ui::when_restart_is_safe(
        get_printer_state(), lifetime_, kLogTag,
        [this](IMoonrakerAPI& api) {
            // Read again: a file changed since the preview is never overwritten.
            helix::ui::read_printer_config(
                get_printer_state(), lifetime_, kLogTag,
                [this, &api](std::optional<macro_edit::PrinterConfig> config) {
                    if (!config) {
                        finish_with(lv_tr("Nothing was changed"),
                                    lv_tr("The config could not be read from the printer. Check "
                                          "the connection, then try again."));
                        return;
                    }
                    const sm::Plan now = sm::plan(
                        *config,
                        material_zoffset::helper_call_macro(get_printer_state().get_discovery()),
                        kZOffsetMacroLine);
                    if (!zoffset_start_macro_same_edit(*plan_, now)) {
                        finish_with(lv_tr("Nothing was changed"),
                                    lv_tr("The config changed since the preview. Close this "
                                          "screen and open it again."));
                        return;
                    }
                    settings_apply::SettingChange change;
                    change.section = "gcode_macro " + plan_->macro;
                    change.files = plan_->files;
                    const bool sent = applier_.apply(
                        api, std::move(change), [this](const settings_apply::Result& r) {
                            auto [heading, body] = zoffset_start_macro_result(r);
                            if (r.outcome == settings_apply::Outcome::Applied ||
                                r.outcome == settings_apply::Outcome::SavedForNextRestart) {
                                finish_with(heading, body);
                            } else {
                                spdlog::warn("[{}] Not applied: {}", kLogTag, r.error);
                                finish_with(heading, body + "\n\n" + by_hand());
                            }
                        });
                    if (!sent) {
                        finish_with(lv_tr("Nothing was changed"),
                                    lv_tr("Another change is still being saved. Try again in a "
                                          "moment."));
                    }
                });
        },
        [this](const std::string& why) { finish_with(lv_tr("Nothing was changed"), why); });
}

} // namespace helix::settings
