// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_filament_catalog_picker.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "core/subject.h"
#include "helix_psram_attr.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {
// Bound only by the picker's XML and set before each show; one picker is up at a time.
helix::WidgetSubjects s_subjects{"FilamentCatalogPickerSubjects",
                                 StaticSubjectRegistry::Lifetime::Process};
// 1 = "Reset to defaults" is offered: a preset-editing caller set a reset callback.
HELIX_PSRAM_BSS helix::Subject s_reset_shown_subject;
// 1 = the preset material's macro row is offered: that caller set a macro callback.
HELIX_PSRAM_BSS helix::Subject s_macro_shown_subject;
// 1 = that material names a macro, whose name the row shows; it reads "None" otherwise.
HELIX_PSRAM_BSS helix::Subject s_macro_set_subject;
// 1 = that macro handles the heating: the row reads "Macro", and "Preheat Macro" otherwise.
HELIX_PSRAM_BSS helix::Subject s_macro_heats_subject;
HELIX_PSRAM_BSS helix::Subject s_macro_name_subject;
HELIX_PSRAM_BSS char s_macro_name_buf[96];

void init_picker_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_INT(s_reset_shown_subject, 0, "catalog_picker_reset_shown", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_macro_shown_subject, 0, "catalog_picker_macro_shown", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_macro_set_subject, 0, "catalog_picker_macro_set", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_macro_heats_subject, 1, "catalog_picker_macro_heats", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_macro_name_subject, s_macro_name_buf, "",
                                  "catalog_picker_macro_name", s_subjects);
    });
}
} // namespace

void FilamentCatalogPickerOverlay::register_callbacks() {
    FilamentCatalogSelector::register_callbacks();
    register_xml_callbacks({
        {"catalog_picker_reset_cb",
         [](lv_event_t* e) {
             auto* self = from_event<FilamentCatalogPickerOverlay>(e);
             if (!self)
                 return;
             if (self->closing_)
                 return;
             // Icon-only, the button does not say what it does: ask once first.
             // An icon-only header action is a circle: as wide as it is tall.
             lv_obj_t* button = lv_event_get_current_target_obj(e);
             lv_obj_update_layout(button);
             if (lv_obj_get_width(button) <= lv_obj_get_height(button)) {
                 ConfirmOptions options;
                 options.owner_token = self->lifetime_.token();
                 modal_confirm(
                     lv_tr("Reset to defaults"),
                     lv_tr("Put this preset back to its default filament?"), ModalSeverity::Warning,
                     lv_tr("Reset"), [self] { self->reset_and_close(); }, options);
                 return;
             }
             self->reset_and_close();
         }},
        {"catalog_picker_macro_cb",
         [](lv_event_t* e) {
             auto* self = from_event<FilamentCatalogPickerOverlay>(e);
             if (!self)
                 return;
             // The macro setting opens over the picker; Back returns to the list.
             if (self->macro_callback_)
                 self->macro_callback_(lv_obj_get_screen(self->get_root()));
         }},
    });
}

void FilamentCatalogPickerOverlay::set_reset_callback(std::function<void()> cb) {
    reset_callback_ = std::move(cb);
}

void FilamentCatalogPickerOverlay::set_macro_callback(MacroOpenCallback cb, std::string macro_name,
                                                      bool macro_heats) {
    macro_callback_ = std::move(cb);
    macro_name_ = std::move(macro_name);
    macro_heats_ = macro_heats;
}

void FilamentCatalogPickerOverlay::open(lv_obj_t* parent, std::optional<std::string> seed_type,
                                        SelectCallback on_select) {
    open(parent, std::move(seed_type), std::nullopt, std::move(on_select));
}

void FilamentCatalogPickerOverlay::set_seed_vendor(std::optional<std::string> vendor) {
    seed_vendor_ = std::move(vendor);
}

void FilamentCatalogPickerOverlay::open(lv_obj_t* parent, std::optional<std::string> seed_type,
                                        std::optional<std::vector<std::string>> allowed_types,
                                        SelectCallback on_select) {
    seed_type_ = std::move(seed_type);
    allowed_types_ = std::move(allowed_types);
    on_select_ = std::move(on_select);
    init_picker_subjects();
    lv_subject_set_int(&s_reset_shown_subject, reset_callback_ ? 1 : 0);
    lv_subject_set_int(&s_macro_shown_subject, macro_callback_ ? 1 : 0);
    lv_subject_set_int(&s_macro_set_subject, macro_name_.empty() ? 0 : 1);
    lv_subject_set_int(&s_macro_heats_subject, macro_heats_ ? 1 : 0);
    lv_subject_set_string(&s_macro_name_subject, macro_name_.c_str());
    show(parent);
}

void FilamentCatalogPickerOverlay::reset_and_close() {
    if (closing_) {
        return;
    }
    closing_ = true;
    if (reset_callback_) {
        reset_callback_();
    }
    close();
}

void FilamentCatalogPickerOverlay::before_show() {
    closing_ = false;
    lv_obj_t* fragment = helix::ui::find_required(get_root(), "catalog_selector", get_name());
    selector_.attach(fragment);
    // A tap on a product row is the pick: it commits and closes the picker.
    selector_.set_row_tapped(
        [this](const helix::printer::EffectiveFilament& ef) { commit_pick(ef); });
    selector_.configure(seed_type_, allowed_types_, seed_vendor_);
    selector_.set_show_edit_affordances(true); // standalone picker allows catalog editing
    selector_.populate();
}

void FilamentCatalogPickerOverlay::on_dismissed() {
    selector_.detach();
    selector_.clear_catalog(); // free the catalog; reloaded on next open()
}

void FilamentCatalogPickerOverlay::on_ui_destroyed() {
    selector_.detach();
}

void FilamentCatalogPickerOverlay::commit_pick(const helix::printer::EffectiveFilament& ef) {
    // A second tap during the slide-out must not pick again or pop the form underneath.
    if (closing_) {
        return;
    }
    closing_ = true;
    // By value: closing frees the catalog @p ef lives in.
    const helix::printer::EffectiveFilament picked = ef;
    if (on_select_) {
        on_select_(picked);
    }
    close();
}

} // namespace helix::ui
