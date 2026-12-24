// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"
#include "filament_product_form.h"
#include "form_panel_overlay.h"
#include "instance_subjects.h"

#include <functional>
#include <string>

namespace helix::ui {

/**
 * @file ui_filament_product_edit_overlay.h
 * @brief Slide-in panel for adding or editing a user filament "product".
 *
 * Writes the authored (sparse) product to config/user_filaments.json via
 * FilamentCatalog::save_user_products, and only on Save. Add mode starts from an
 * empty form; edit mode pre-fills from the resolved catalog entry and, on save,
 * writes an overlay entry that overrides that id (whether the source was a
 * built-in or a prior user entry). Back with edits asks before dropping them.
 *
 * Main-thread only: everything runs from UI event handlers, so there is no
 * AsyncLifetimeGuard / background-thread work here.
 *
 * ## Usage:
 * @code
 * FilamentProductEditOverlay panel;
 * panel.set_on_saved([](const std::string& saved_id) { refresh_list(); });
 * panel.show_for_add(parent);            // add
 * panel.show_for_edit(parent, "poly-x"); // edit / override by id
 * @endcode
 */
class FilamentProductEditOverlay : public FormPanelOverlay {
  public:
    /// Fired after a successful save or delete/restore. @p saved_id is the id
    /// that was written (empty after a delete/restore-defaults). Lets the host
    /// reload the catalog and focus the change.
    using SavedCallback = std::function<void(const std::string& saved_id)>;

    FilamentProductEditOverlay();
    ~FilamentProductEditOverlay() override;

    FilamentProductEditOverlay(const FilamentProductEditOverlay&) = delete;
    FilamentProductEditOverlay& operator=(const FilamentProductEditOverlay&) = delete;

    void set_on_saved(SavedCallback cb);

    /// Empty form; id defaults from brand+name when left blank, type defaults
    /// to the first material.
    bool show_for_add(lv_obj_t* parent);
    /// Pre-fill from the resolved catalog entry for @p product_id.
    bool show_for_edit(lv_obj_t* parent, const std::string& product_id);

    [[nodiscard]] const char* get_name() const override {
        return "Filament Product Edit";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "filament_product_edit_overlay";
    }
    /// A form seeded per open: its fields live only in the widgets.
    bool keep_tree_when_closed() const override {
        return false;
    }
    lv_obj_t* create(lv_obj_t* parent) override;
    void register_callbacks() override;
    HELIX_KIND_TAG(FilamentProductEditOverlay)

  protected:
    void before_show() override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    enum class Mode { Add, Edit };

    // State
    Mode mode_ = Mode::Add;
    std::string edit_id_;         ///< id being edited (edit mode)
    bool is_builtin_ = false;     ///< edit target resolves in the shipped catalog
    bool has_overlay_ = false;    ///< an overlay entry already exists for edit_id_
    bool populating_ = false;     ///< fields are being filled, not typed in
    FilamentFormValues baseline_; ///< the form as it was filled, to tell edits from none
    SavedCallback on_saved_;

    helix::Subject title_subject_{}; ///< "Add Filament" / "Edit Filament"
    char title_buf_[64]{};
    helix::Subject show_delete_subject_{}; ///< 1 when Delete applies (a user entry, edit mode)
    helix::Subject
        show_restore_subject_{}; ///< 1 when Restore Defaults applies (a built-in with an override)
    helix::Subject dirty_subject_{}; ///< 1 while the form differs from how it was filled
    // Published under names this instance alone holds: the Filament panel and
    // the AMS editor each keep a catalog picker, and with it one of these, alive.
    helix::InstanceSubjects names_{"filament_product"}; ///< After the subjects it publishes

    // Internal Methods
    void init_subjects() override;
    void populate_type_dropdown(const std::string& selected_type);
    void populate_fields();
    FilamentFormValues read_form() const;
    void configure_secondary_buttons();
    void handle_changed();
    void handle_save();
    void handle_secondary();
};

} // namespace helix::ui
