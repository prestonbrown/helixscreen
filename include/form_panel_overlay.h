// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "overlay_base.h"

#include <functional>

namespace helix::ui {

/// Typing in @p content's text fields scrolls the form, never the page, so the header
/// stays on screen; Enter goes to the next one-line or notes field, and on the last
/// closes the keyboard, which uncovers the footer. Safe to call again on the same tree.
/// With @p reveal (a dialog's button row) the page is lifted instead, far enough that
/// @p reveal stays above the keyboard too.
void wire_form_fields(lv_obj_t* content, lv_obj_t* reveal = nullptr);

/**
 * A slide-in panel for a form that composes one thing: a Save, nothing
 * written until Save, and a question before the user's Back drops what was typed.
 *
 * A subclass says whether the form holds edits (form_dirty()), writes them from its
 * Save callback, and leaves with leave() once they are written. begin_save() and
 * end_save() fence the write: a second tap while one is out does nothing, and a
 * failed write keeps the panel open with what was typed.
 *
 * Back with edits asks once (a confirmation dialog) through
 * IPanelLifecycle::hold_user_back(); without edits it just goes back.
 */
class FormPanelOverlay : public OverlayBase {
  public:
    bool hold_user_back() override;
    bool hold_user_navigation(int panel_id) override;

  protected:
    /// The form holds edits that leaving would lose.
    [[nodiscard]] virtual bool form_dirty() const = 0;

    /// Per-open reset; a subclass's before_show() calls it first.
    void before_show() override;
    void on_deactivating(DeactivateReason reason) override;

    /// Leave without asking: after a Save that wrote, or after the user discards.
    void leave();

    /// Start a save. False while another one is still out: the tap is a repeat.
    [[nodiscard]] bool begin_save();
    /// The write answered, either way.
    void end_save();
    [[nodiscard]] bool saving() const {
        return saving_;
    }

    /// Counts opens, so an answer that arrives after a reopen can tell it is not for this one.
    [[nodiscard]] unsigned open_generation() const {
        return open_generation_;
    }

  private:
    /// Raise the discard question; @p discard runs if the user confirms.
    bool ask_to_discard(std::function<void()> discard);

    bool leaving_ = false;
    bool saving_ = false;
    unsigned open_generation_ = 0;
    WidgetRef discard_dialog_;
};

} // namespace helix::ui
