// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_color_picker_modal.h"

#include "core/subject.h"
#include "form_panel_overlay.h"
#include "instance_subjects.h"
#include "spool_source.h"
#include "spoolman_types.h"

#include <functional>
#include <memory>
#include <string>

namespace helix {
class IMoonrakerAPI;
}

namespace helix::ui {

/**
 * @file ui_spoolman_edit_overlay.h
 * @brief Slide-in panel for editing a spool's properties
 *
 * Displays a form with editable spool fields (remaining weight, spool weight,
 * price, location, lot number, notes) alongside read-only info (vendor, material,
 * color) and a 3D spool preview that updates live.
 *
 * Nothing is written until Save. Back with edits asks before dropping them. A save
 * that fails keeps the panel open with what was typed; an answer that arrives after
 * the panel closed, or was reopened for another spool, never touches that spool's form.
 *
 * ## Usage:
 * @code
 * helix::ui::SpoolEditOverlay panel;
 * panel.set_completion_callback([](bool saved) {
 *     if (saved) { refresh_spool_list(); }
 * });
 * panel.show_for_spool(parent, spool_info, api);
 * @endcode
 */
class SpoolEditOverlay : public FormPanelOverlay {
  public:
    using CompletionCallback = std::function<void(bool saved)>;

    SpoolEditOverlay();
    ~SpoolEditOverlay() override;

    SpoolEditOverlay(const SpoolEditOverlay&) = delete;
    SpoolEditOverlay& operator=(const SpoolEditOverlay&) = delete;

    /**
     * @brief Show the panel for editing a spool
     * @param parent Parent screen
     * @param spool Spool info to edit
     * @param api IMoonrakerAPI for PATCH calls
     * @return true if the panel was created successfully
     */
    bool show_for_spool(lv_obj_t* parent, const SpoolInfo& spool, IMoonrakerAPI* api);

    /**
     * @brief Show the panel for editing a spool of any spool source
     * @param source Where the spool lives; its capabilities decide which fields show
     */
    bool show_for_source(lv_obj_t* parent, const SpoolInfo& spool,
                         std::shared_ptr<helix::ISpoolSource> source);

    /// Called with true once an edit saved, and with false when the panel closes without one.
    void set_completion_callback(CompletionCallback callback);

    [[nodiscard]] const char* get_name() const override {
        return "Spool Edit";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "spoolman_edit_overlay";
    }
    /// A form seeded per open: its fields live only in the widgets.
    bool keep_tree_when_closed() const override {
        return false;
    }
    lv_obj_t* create(lv_obj_t* parent) override;
    void init_subjects() override;
    void register_callbacks() override;
    HELIX_KIND_TAG(SpoolEditOverlay)

  protected:
    void before_show() override;
    void on_dismissed() override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    // State
    SpoolInfo original_spool_;
    SpoolInfo working_spool_;
    std::shared_ptr<helix::ISpoolSource> source_;
    CompletionCallback completion_callback_;
    ColorPickerModal color_picker_;
    bool saved_ = false; ///< this open ended in a save, so closing it is not a "false"
    bool populating_ = false;

    // Subjects, published under names this instance alone holds
    helix::Subject title_subject_{};
    char title_buf_[48]{};
    helix::Subject material_subject_{};
    char material_buf_[64]{};
    helix::Subject color_subject_{};
    char color_buf_[64]{};
    helix::Subject vendor_subject_{};
    char vendor_buf_[96]{};
    /// 1 = the source prices spools, else the Price field is hidden.
    helix::Subject price_shown_subject_{};
    /// 1 = a label can be printed for the spool.
    helix::Subject labels_shown_subject_{};
    /// 1 while the form differs from how it was filled.
    helix::Subject dirty_subject_{};
    helix::InstanceSubjects names_{"spool_edit"}; ///< After the subjects it publishes

    // Internal Methods
    void populate_fields();
    void read_fields_into(SpoolInfo& spool);
    void register_textareas();
    void update_spool_preview();
    [[nodiscard]] bool is_dirty() const;
    bool validate_fields();
    void update_dirty();
    [[nodiscard]] lv_obj_t* find_field(const char* name) const;
    void fire_completion(bool saved);

    // Event Handlers
    void handle_field_changed();
    void handle_reset();
    void handle_save();
    void handle_color_clicked();
#if HELIX_HAS_LABEL_PRINTER
    void handle_print_label();
#endif
};

} // namespace helix::ui
