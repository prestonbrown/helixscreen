// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_modal.h"
#include "ui_pending_question_overlay.h"

#include "preflight_validator.h"

#include <functional>
#include <vector>

namespace helix::ui {

/**
 * @file ui_preflight_check_modal.h
 * @brief Enriched pre-flight filament check, a dialog or a slide-in panel
 *
 * Shown by the print-start gate in place of a plain confirmation dialog: a
 * dialog for one problem, a panel for several (show_preflight_check()). For
 * each required tool it renders a row with:
 *   - "Tx" label
 *   - the slicer-intended color swatch
 *   - an arrow
 *   - the actually-seated slot color swatch (or an "EMPTY" label)
 *   - a severity glyph (✓ / ⚠ / ✗)
 * plus an explanation line and three actions:
 *   - Map Filament… (tertiary; only when the active backend supports remap)
 *   - Cancel        (secondary)
 *   - Print Anyway  (primary)
 *
 * Seated color/material is looked up from
 * AmsState::collect_available_slots() by ToolCheck::mapped_slot — the
 * ToolCheck itself only carries the intended color/material.
 */

/// What the user can do about a blocked print. A dismissal of either shape runs
/// on_closed alone, which means Cancel.
struct PreflightActions {
    std::function<void()> on_force; ///< Print Anyway
    std::function<void()> on_remap; ///< Map Filament…, offered only when a remap can be done
    std::function<void()>
        on_closed; ///< Once the question closes, however it closed, after the above
};

/// The problems the check lists: each tool that is not fine.
[[nodiscard]] int preflight_problem_count(const helix::PreflightResult& result);

/// Show the check: a dialog for one problem, a panel for several.
/// @return false when neither could be shown; no action has run then
bool show_preflight_check(const helix::PreflightResult& result, PreflightActions actions);

/// The rows and lines of the check, filled into either shape.
class PreflightContent {
  public:
    void set_checks(const helix::PreflightResult& result) {
        result_ = result;
    }
    /// Fill preflight_tool_list under @p root and publish the lines below it.
    void populate(lv_obj_t* root);
    /// Write the file's material to the slot material_fix() names: the next
    /// Print checks again against what the slot then holds.
    void apply_material_fix();

    static void init_subjects();

  private:
    void build_rows(lv_obj_t* list);
    lv_obj_t* create_tool_row(lv_obj_t* list, const helix::ToolCheck& check,
                              const std::vector<helix::AvailableSlot>& slots);

    helix::PreflightResult result_;
};

/// The dialog shape. One-shot: shown through Modal::show_owned(), which hands
/// the instance to ModalStack to free when its entry goes (#1382).
class PreflightCheckModal : public Modal {
  public:
    using Action = std::function<void()>;

    PreflightCheckModal();

    const char* get_name() const override {
        return "Preflight Check";
    }
    const char* component_name() const override {
        return "preflight_check_modal";
    }
    HELIX_KIND_TAG(PreflightCheckModal)

    /// Copy in the check data to render.
    void set_checks(const helix::PreflightResult& result) {
        content_.set_checks(result);
    }

    /// "Print Anyway" callback.
    void set_on_force(Action a) {
        on_force_ = std::move(a);
    }
    /// "Map Filament…" callback (only invoked when the Map Filament button is shown).
    void set_on_remap(Action a) {
        on_remap_ = std::move(a);
    }
    /// Runs once the modal closes, however it closed, after any Print Anyway
    /// or Remap callback.
    void set_on_closed(Action a) {
        on_closed_ = std::move(a);
    }

    void apply_material_fix() {
        content_.apply_material_fix();
        hide();
    }

  protected:
    void on_show() override;
    void on_ok() override { // Print Anyway
        if (on_force_)
            on_force_();
        hide();
    }
    void on_cancel() override { // Cancel
        hide();
    }
    void on_tertiary() override { // Map Filament…
        if (on_remap_)
            on_remap_();
        hide();
    }
    void on_hide() override {
        if (auto closed = std::move(on_closed_)) {
            on_closed_ = nullptr;
            closed();
        }
    }

  private:
    PreflightContent content_;
    Action on_force_, on_remap_, on_closed_;
};

/// The panel shape, one per process. Back, a navigation and Cancel are alike.
class PreflightCheckOverlay : public PendingQuestionOverlay {
  public:
    HELIX_KIND_TAG(PreflightCheckOverlay)

    const char* get_name() const override {
        return "Preflight Check";
    }
    const char* xml_component() const override {
        return "preflight_check_overlay";
    }

    bool show_checks(const helix::PreflightResult& result, PreflightActions actions);
    /// A button was tapped: close, then run @p action (nullptr is Cancel).
    void choose(std::function<void()> PreflightActions::*action);
    void apply_material_fix();

    void init_subjects() override;
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;

  protected:
    void closed(bool left) override;

  private:
    PreflightContent content_;
    PreflightActions actions_;
};

PreflightCheckOverlay& get_preflight_check_overlay();

} // namespace helix::ui
