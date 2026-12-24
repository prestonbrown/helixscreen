// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_new_vendor_overlay.h"

#include "ui_callback_helpers.h"

#include "core/text_io.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

bool NewVendorOverlay::open(lv_obj_t* parent, AddCallback on_add) {
    on_add_ = std::move(on_add);
    return show(parent);
}

void NewVendorOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(name_ok_subject_, 0, "new_vendor_name_ok", subjects_);
}

void NewVendorOverlay::register_callbacks() {
    register_xml_callbacks({
        {"new_vendor_name_changed_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<NewVendorOverlay>(e))
                 self->handle_name_changed();
         }},
        {"new_vendor_save_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<NewVendorOverlay>(e))
                 self->handle_save();
         }},
    });
}

void NewVendorOverlay::before_show() {
    FormPanelOverlay::before_show();
    lv_subject_set_int(&name_ok_subject_, 0);
}

std::string NewVendorOverlay::field_text(const char* name) const {
    lv_obj_t* field = lv_obj_find_by_name(get_root(), name);
    const char* text = field ? lv_textarea_get_text(field) : nullptr;
    return text ? text : "";
}

bool NewVendorOverlay::form_dirty() const {
    return get_root() != nullptr &&
           (!field_text("new_vendor_name").empty() || !field_text("new_vendor_url").empty());
}

void NewVendorOverlay::handle_name_changed() {
    const bool ok = !helix::text_io::trim(field_text("new_vendor_name")).empty();
    lv_subject_set_int(&name_ok_subject_, ok ? 1 : 0);
}

void NewVendorOverlay::handle_save() {
    if (!begin_save())
        return;
    const std::string name = field_text("new_vendor_name");
    if (helix::text_io::trim(name).empty() || !on_add_ ||
        !on_add_(name, field_text("new_vendor_url"))) {
        end_save(); // refused: the panel stays open with what was typed
        return;
    }
    leave();
}

} // namespace helix::ui
