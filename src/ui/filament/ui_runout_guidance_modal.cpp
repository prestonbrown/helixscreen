// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_runout_guidance_modal.h"

#include "ui_icon.h"

#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>

#include <cstring>

std::string RunoutGuidanceModal::switching_text(const std::string& target_name) {
    return fmt::format(
        fmt::runtime(lv_tr("Switching to {}. The printer heats and purges it, then resumes the "
                           "print.")),
        target_name);
}

void RunoutGuidanceModal::publish_resume_text() {
    const char* text = lv_subject_get_int(&autofeed_capable_subject_) == 1 ? lv_tr("Load & Resume")
                                                                           : lv_tr("Resume Print");
    if (std::strcmp(text, lv_subject_get_string(&resume_text_subject_)) != 0) {
        lv_subject_set_string(&resume_text_subject_, text);
    }
}

void RunoutGuidanceModal::on_show() {
    // The language may have changed since the label was last published.
    publish_resume_text();
    set_int_if_changed(&leaves_notice_subject_, on_left_ ? 1 : 0);

    // The XML header icon is the runout warning; an advisory show (a tap on the
    // home Filament tile) takes the neutral filament glyph instead.
    if (lv_subject_get_int(&advisory_subject_) == 1) {
        if (lv_obj_t* icon = find_widget("dialog_icon")) {
            helix::ui::icon::set_source(icon, "filament");
            helix::ui::icon::set_variant(icon, "primary");
        }
    }

    // RunoutGuidanceModal has 6 buttons for runout handling:
    // - btn_load_filament → on_ok() (primary action)
    // - btn_unload_filament → on_quaternary() (unload before loading new)
    // - btn_purge → on_quinary() (purge after loading)
    // - btn_resume → on_cancel() (resume paused print)
    // - btn_cancel_print → on_tertiary() (cancel print)
    // - btn_ok → on_senary() (dismiss when idle), btn_leave the same while paused
    wire_ok_button("btn_load_filament");
    wire_quaternary_button("btn_unload_filament");
    wire_quinary_button("btn_purge");
    wire_cancel_button("btn_resume");
    wire_tertiary_button("btn_cancel_print");
    wire_senary_button("btn_ok");
    wire_senary_button("btn_leave");
    wire_button("btn_other_head", "OtherHead", other_head_button_cb);
}
