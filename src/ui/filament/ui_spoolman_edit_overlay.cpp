// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spoolman_edit_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_keyboard_manager.h"
#include "ui_spool_canvas.h"
#include "ui_toast_manager.h"

#include "color_recents.h"
#include "core/update_queue.h"
#include "label_printer_settings.h"
#if HELIX_HAS_LABEL_PRINTER
#include "ipp_print_modal.h"
#include "label_printer_utils.h"
#endif
#include "color_utils.h"
#include "core/subject.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "spool_source_spoolman.h"
#include "spoolman_catalog_search.h"
#include "theme_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <tuple>

#include "hv/json.hpp"

namespace helix::ui {

// Construction / Destruction

SpoolEditOverlay::SpoolEditOverlay() = default;

SpoolEditOverlay::~SpoolEditOverlay() = default;

// Public API

void SpoolEditOverlay::set_completion_callback(CompletionCallback callback) {
    completion_callback_ = std::move(callback);
}

bool SpoolEditOverlay::show_for_spool(lv_obj_t* parent, const SpoolInfo& spool,
                                      IMoonrakerAPI* api) {
    return show_for_source(parent, spool,
                           api != nullptr ? std::make_shared<SpoolmanSpoolSource>(api) : nullptr);
}

bool SpoolEditOverlay::show_for_source(lv_obj_t* parent, const SpoolInfo& spool,
                                       std::shared_ptr<helix::ISpoolSource> source) {
    original_spool_ = spool;
    working_spool_ = spool;
    source_ = std::move(source);

    if (!show(parent)) {
        return false;
    }

    spdlog::info("[SpoolEditOverlay] Shown for spool {} ({})", spool.id, spool.display_name());
    return true;
}

// Overlay Hooks

lv_obj_t* SpoolEditOverlay::create(lv_obj_t* parent) {
    lv_xml_register_subject(lv_xml_component_get_scope("spoolman_edit_overlay"),
                            "label_printer_configured", helix::label_printer_configured_subject());
    return create_overlay_from_xml(parent, xml_component(), names_.attrs());
}

void SpoolEditOverlay::before_show() {
    FormPanelOverlay::before_show();
    saved_ = false;

    SpoolSourceCaps caps = full_spool_source_caps();
    if (source_) {
        caps = source_->caps();
    }
    lv_subject_set_int(&price_shown_subject_, caps.price ? 1 : 0);
    lv_subject_set_int(&labels_shown_subject_, caps.labels ? 1 : 0);

    // Suppress field change events during initial population — setting textarea
    // text fires VALUE_CHANGED which would read formatted values back, and
    // float→string→float round-trips can drift (e.g. 999.7 → "1000" → 1000.0)
    populating_ = true;
    populate_fields();
    populating_ = false;

    // Snap original values to match formatted field values so is_dirty()
    // compares what the user sees, not raw API doubles
    read_fields_into(original_spool_);
    working_spool_ = original_spool_;

    register_textareas();
    update_spool_preview();
    update_dirty();
}

void SpoolEditOverlay::on_dismissed() {
    spdlog::debug("[SpoolEditOverlay] dismissed");
    if (!saved_) {
        fire_completion(false);
    }
}

bool SpoolEditOverlay::form_dirty() const {
    return get_root() != nullptr && is_dirty();
}

void SpoolEditOverlay::fire_completion(bool saved) {
    if (completion_callback_) {
        completion_callback_(saved);
    }
}

// Internal Methods

void SpoolEditOverlay::init_subjects() {
    if (!names_.empty()) {
        return;
    }
    price_shown_subject_.init_int(1);
    names_.publish(&price_shown_subject_, "price_shown_subject", "price_shown");
    labels_shown_subject_.init_int(1);
    names_.publish(&labels_shown_subject_, "labels_shown_subject", "labels_shown");
    dirty_subject_.init_int(0);
    names_.publish(&dirty_subject_, "dirty_subject", "dirty");
    for (auto [subject, buf, size, prop, suffix] :
         {std::make_tuple(std::addressof(title_subject_), title_buf_, sizeof(title_buf_),
                          "title_subject", "title"),
          std::make_tuple(std::addressof(material_subject_), material_buf_, sizeof(material_buf_),
                          "material_subject", "material"),
          std::make_tuple(std::addressof(color_subject_), color_buf_, sizeof(color_buf_),
                          "color_subject", "color"),
          std::make_tuple(std::addressof(vendor_subject_), vendor_buf_, sizeof(vendor_buf_),
                          "vendor_subject", "vendor")}) {
        subject->init_string(buf, nullptr, size, "");
        names_.publish(subject->get(), prop, suffix);
    }
}

void SpoolEditOverlay::populate_fields() {
    if (!get_root()) {
        return;
    }

    const std::string title_text = fmt::format(lv_tr("Edit Spool #{}"), working_spool_.id);
    lv_subject_set_string(&title_subject_, title_text.c_str());

    // Read-only info lines
    lv_subject_set_string(&material_subject_, working_spool_.material.empty()
                                                  ? lv_tr("Unknown")
                                                  : working_spool_.material.c_str());

    // Spoolman stores no colour name, only color_hex, so the human label is
    // derived the same way the AMS card derives it; filament_name is the
    // user's own filament name and does not belong under a "Colour" heading.
    std::string color;
    auto rgb = helix::parse_hex_color(working_spool_.color_hex);
    if (rgb) {
        color = helix::get_color_name_from_hex(*rgb);
    }
    if (color.empty()) {
        color = working_spool_.color_hex.empty() ? lv_tr("No color") : working_spool_.color_hex;
    }
    lv_subject_set_string(&color_subject_, color.c_str());

    lv_subject_set_string(&vendor_subject_, working_spool_.vendor.empty()
                                                ? lv_tr("Unknown")
                                                : working_spool_.vendor.c_str());

    // Editable fields
    lv_obj_t* remaining_field = find_field("field_remaining");
    if (remaining_field) {
        // A weight the record does not state is an empty field that says so, never a number.
        char buf[16] = "";
        if (working_spool_.remaining_known()) {
            snprintf(buf, sizeof(buf), "%.0f", working_spool_.remaining_weight_g);
        }
        lv_textarea_set_text(remaining_field, buf);
        // DECLARATIVE_OK: the hint depends on this spool, which is data
        lv_textarea_set_placeholder_text(
            remaining_field, working_spool_.remaining_known() ? "1000" : lv_tr("Unknown"));
    }

    lv_obj_t* spool_weight_field = find_field("field_spool_weight");
    if (spool_weight_field) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.0f", working_spool_.spool_weight_g);
        lv_textarea_set_text(spool_weight_field, buf);
    }

    lv_obj_t* price_field = find_field("field_price");
    if (price_field) {
        lv_textarea_set_text(price_field, format_spool_price(working_spool_.price).c_str());
    }

    lv_obj_t* lot_field = find_field("field_lot_nr");
    if (lot_field) {
        lv_textarea_set_text(lot_field, working_spool_.lot_nr.c_str());
    }

    lv_obj_t* location_field = find_field("field_location");
    if (location_field) {
        lv_textarea_set_text(location_field, working_spool_.location.c_str());
    }

    lv_obj_t* comment_field = find_field("field_comment");
    if (comment_field) {
        lv_textarea_set_text(comment_field, working_spool_.comment.c_str());
    }
}

void SpoolEditOverlay::read_fields_into(SpoolInfo& spool) {
    if (!get_root()) {
        return;
    }

    lv_obj_t* field = find_field("field_remaining");
    if (field) {
        const char* text = lv_textarea_get_text(field);
        // An empty field of a spool whose weight is unknown stays unknown.
        const double none = original_spool_.remaining_known() ? 0 : SpoolInfo::kRemainingUnknown;
        spool.remaining_weight_g = (text && text[0]) ? std::atof(text) : none;
    }

    field = find_field("field_spool_weight");
    if (field) {
        const char* text = lv_textarea_get_text(field);
        spool.spool_weight_g = (text && text[0]) ? std::atof(text) : 0;
    }

    field = find_field("field_price");
    if (field) {
        const char* text = lv_textarea_get_text(field);
        spool.price = (text && text[0]) ? std::atof(text) : 0;
    }

    field = find_field("field_lot_nr");
    if (field) {
        const char* text = lv_textarea_get_text(field);
        spool.lot_nr = text ? text : "";
    }

    field = find_field("field_location");
    if (field) {
        const char* text = lv_textarea_get_text(field);
        spool.location = text ? text : "";
    }

    field = find_field("field_comment");
    if (field) {
        const char* text = lv_textarea_get_text(field);
        spool.comment = text ? text : "";
    }
}

void SpoolEditOverlay::register_textareas() {
    if (!get_root()) {
        return;
    }

    // Field names in tab order — single-line fields first, then multiline Notes
    static constexpr const char* field_names[] = {
        "field_remaining", "field_spool_weight", "field_price",
        "field_location",  "field_lot_nr",       "field_comment",
    };
    static constexpr int num_fields = sizeof(field_names) / sizeof(field_names[0]);

    // Collect textarea widgets
    lv_obj_t* fields[num_fields] = {};
    for (int i = 0; i < num_fields; i++) {
        fields[i] = find_field(field_names[i]);
    }

    // Add Enter-to-next-field for single-line fields (not the multiline Notes)
    // LVGL fires LV_EVENT_READY on the textarea when Enter is pressed on a one-line textarea.
    // For multiline textareas, Enter inserts a newline instead (no READY event).
    // We must explicitly re-show the keyboard because LVGL's default keyboard handler
    // hides it on READY before our handler runs.
    for (int i = 0; i < num_fields - 1; i++) {
        if (fields[i] && fields[i + 1]) {
            lv_obj_add_event_cb(
                fields[i],
                [](lv_event_t* e) {
                    auto* next = static_cast<lv_obj_t*>(lv_event_get_user_data(e));
                    if (next) {
                        lv_group_focus_obj(next);
                        KeyboardManager::instance().show(next);
                    }
                },
                LV_EVENT_READY, fields[i + 1]);
        }
    }

    spdlog::debug("[SpoolEditOverlay] Registered {} textareas with keyboard", num_fields);
}

void SpoolEditOverlay::update_spool_preview() {
    if (!get_root()) {
        return;
    }

    lv_obj_t* canvas = find_field("spool_preview");
    if (!canvas) {
        return;
    }

    // Set color from spool's hex color
    uint32_t rgb = helix::parse_hex_color(working_spool_.color_hex)
                       .value_or(lv_color_to_u32(theme_manager_get_color("text_muted")) & 0xFFFFFF);
    helix::ui::spool_canvas_set_filament(canvas, rgb, working_spool_.multi_color_hexes,
                                         helix::ui::swatch_finish(working_spool_.finish()),
                                         working_spool_.is_translucent());

    // Set fill level from remaining weight; an unweighed spool draws full, the
    // same answer SlotInfo::display_fill_level() gives for a lane with no weights.
    float fill_level = 1.0f;
    if (working_spool_.initial_weight_g > 0 && working_spool_.remaining_known()) {
        fill_level = static_cast<float>(working_spool_.remaining_weight_g) /
                     static_cast<float>(working_spool_.initial_weight_g);
        fill_level = std::max(0.0f, std::min(1.0f, fill_level));
    }
    ui_spool_canvas_set_fill_level(canvas, fill_level);
    ui_spool_canvas_redraw(canvas);
}

bool SpoolEditOverlay::is_dirty() const {
    return std::abs(working_spool_.remaining_weight_g - original_spool_.remaining_weight_g) > 0.1 ||
           std::abs(working_spool_.spool_weight_g - original_spool_.spool_weight_g) > 0.1 ||
           std::abs(working_spool_.price - original_spool_.price) > 0.001 ||
           working_spool_.lot_nr != original_spool_.lot_nr ||
           working_spool_.location != original_spool_.location ||
           working_spool_.comment != original_spool_.comment ||
           working_spool_.color_hex != original_spool_.color_hex;
}

bool SpoolEditOverlay::validate_fields() {
    if (!get_root()) {
        return true;
    }

    // Numeric fields that must be >= 0
    static constexpr const char* numeric_fields[] = {
        "field_remaining",
        "field_spool_weight",
        "field_price",
    };

    lv_color_t color_valid = theme_manager_get_color("text");
    lv_color_t color_invalid = theme_manager_get_color("danger");
    bool all_valid = true;

    for (const char* field_name : numeric_fields) {
        lv_obj_t* field = find_field(field_name);
        if (!field) {
            continue;
        }

        // Check if value is negative
        const char* text = lv_textarea_get_text(field);
        bool valid = true;
        if (text && text[0] != '\0') {
            double val = std::atof(text);
            if (val < 0) {
                valid = false;
            }
        }

        // Set the label color — label is first child of the field's parent container
        lv_obj_t* container = lv_obj_get_parent(field);
        if (container) {
            lv_obj_t* label = lv_obj_get_child(container, 0);
            if (label) {
                lv_obj_set_style_text_color(label, valid ? color_valid : color_invalid, 0);
            }
        }

        if (!valid) {
            all_valid = false;
        }
    }

    return all_valid;
}

void SpoolEditOverlay::update_dirty() {
    lv_subject_set_int(&dirty_subject_, is_dirty() ? 1 : 0);
}

lv_obj_t* SpoolEditOverlay::find_field(const char* name) const {
    return get_root() ? lv_obj_find_by_name(get_root(), name) : nullptr;
}

// Event Handlers

void SpoolEditOverlay::handle_field_changed() {
    if (!get_root() || populating_) {
        return;
    }

    read_fields_into(working_spool_);
    validate_fields();
    update_spool_preview();
    update_dirty();
}

void SpoolEditOverlay::handle_reset() {
    spdlog::debug("[SpoolEditOverlay] Resetting to original values");

    working_spool_ = original_spool_;

    populating_ = true;
    populate_fields();
    populating_ = false;

    validate_fields();
    update_spool_preview();
    update_dirty();

    ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Reset to original values"), 2000);
}

void SpoolEditOverlay::handle_save() {
    if (!is_dirty()) {
        return;
    }

    if (!validate_fields()) {
        spdlog::debug("[SpoolEditOverlay] Save blocked — validation errors");
        return;
    }

    if (!source_) {
        spdlog::warn("[SpoolEditOverlay] No spool source, cannot save");
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("API not available"), 3000);
        return;
    }

    // A second tap while the write is out sends nothing.
    if (!begin_save()) {
        return;
    }

    spdlog::info("[SpoolEditOverlay] Saving spool {} edits", working_spool_.id);

    // Everything the answer needs is copied here: it may arrive after this panel closed or
    // opened for another spool, and must act for the spool that was saved.
    const int spool_id = working_spool_.id;
    const unsigned generation = open_generation();
    const bool color_changed = working_spool_.color_hex != original_spool_.color_hex;
    const std::string saved_color = working_spool_.color_hex;
    const CompletionCallback done = completion_callback_;
    auto token = object_lifetime_.token();

    source_->edit(
        original_spool_, working_spool_,
        [this, token, spool_id, generation, color_changed, saved_color, done]() {
            spdlog::info("[SpoolEditOverlay] All changes saved for spool {}", spool_id);
            token.defer("SpoolEditOverlay::on_all_saved", [this, generation, color_changed,
                                                           saved_color, done]() {
                // A saved color change commits the color: it joins the filament recents.
                if (color_changed) {
                    if (const auto rgb = helix::parse_hex_color(saved_color)) {
                        helix::ColorRecents::remember(helix::ColorRecents::Kind::Filament, *rgb);
                    }
                }
                ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Spool saved"), 2000);
                if (done) {
                    done(true);
                }
                // Also when the panel is covered (a print started, the color page is up): the
                // save is done, so the panel goes, wherever it sits in the stack.
                if (generation == open_generation()) {
                    saved_ = true;
                    close();
                }
            });
        },
        [this, token, spool_id, generation](const std::string& message) {
            spdlog::error("[SpoolEditOverlay] Failed to save spool {}: {}", spool_id, message);
            token.defer("SpoolEditOverlay::save_failed", [this, generation]() {
                ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Failed to save spool"),
                                              3000);
                // The panel stays open with what was typed, ready for another try.
                if (generation == open_generation()) {
                    end_save();
                }
            });
        });
}

void SpoolEditOverlay::handle_color_clicked() {
    // Parse current color_hex to get initial RGB
    uint32_t initial_color = helix::parse_hex_color(working_spool_.color_hex).value_or(0x808080);

    color_picker_.set_color_callback([this](uint32_t color_rgb, const std::string& color_name) {
        // Update working spool with new color
        // A translucent filament stays translucent under a new color.
        const bool translucent = working_spool_.is_translucent();
        working_spool_.color_hex =
            std::string("#") + helix::spoolman::color_hex_for(color_rgb, translucent);
        // One picked color replaces a multi-color filament's list, so the
        // save sends color_hex and clears the list.
        working_spool_.multi_color_hexes.clear();
        working_spool_.multi_color_direction.clear();
        // color_hex is the only colour Spoolman stores, and the only one
        // build_spool_patches() PATCHes. The picker's colour word is a display
        // string; it must not land in filament_name, which is the user's own
        // Spoolman filament name.

        const std::string display = color_name.empty() ? working_spool_.color_hex : color_name;
        lv_subject_set_string(&color_subject_, display.c_str());
        update_spool_preview();
        update_dirty();
    });

    lv_obj_t* parent = get_root() ? lv_obj_get_screen(get_root()) : lv_screen_active();
    color_picker_.show_with_color(parent, initial_color);
}

#if HELIX_HAS_LABEL_PRINTER
void SpoolEditOverlay::handle_print_label() {
    auto& settings = helix::LabelPrinterSettingsManager::instance();

    if (!settings.is_configured()) {
        ToastManager::instance().show(ToastSeverity::INFO,
                                      lv_tr("Set up your label printer in Settings"), 3000);
        return;
    }

    auto print_cb = [](bool success, const std::string& error) {
        if (success) {
            ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Label printed"), 2000);
        } else {
            spdlog::error("[SpoolEditOverlay] Print failed: {}", error);
            ToastManager::instance().show(ToastSeverity::ERROR,
                                          helix::friendly_label_printer_error(error).c_str(), 5000);
        }
    };

    if (!helix::maybe_show_ipp_print_modal(working_spool_, print_cb)) {
        ToastManager::instance().show(ToastSeverity::INFO, helix::printing_label_message().c_str(),
                                      2000);
        helix::print_spool_label(working_spool_, print_cb);
    }
}
#endif

// Callback Registration

void SpoolEditOverlay::register_callbacks() {
    register_xml_callbacks({
        {"spoolman_edit_field_changed_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<SpoolEditOverlay>(e)) {
                 self->handle_field_changed();
             }
         }},
        {"spoolman_edit_reset_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<SpoolEditOverlay>(e)) {
                 self->handle_reset();
             }
         }},
        {"spoolman_edit_save_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<SpoolEditOverlay>(e)) {
                 self->handle_save();
             }
         }},
        {"spoolman_edit_color_clicked_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<SpoolEditOverlay>(e)) {
                 self->handle_color_clicked();
             }
         }},
#if HELIX_HAS_LABEL_PRINTER
        {"spoolman_edit_print_label_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<SpoolEditOverlay>(e)) {
                 self->handle_print_label();
             }
         }},
#endif
    });
    spdlog::debug("[SpoolEditOverlay] Callbacks registered");
}

} // namespace helix::ui
