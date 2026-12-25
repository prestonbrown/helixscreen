// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "overlay_base.h"

/**
 * @file ui_pending_question_overlay.h
 * @brief A slide-in panel that holds a question waiting on the user
 *
 * The panel form of a dialog: it is left open only by an answer, by its owner,
 * or by the user (or a navigation) walking away from it, which closed() reports
 * the way a dialog reports a dismissal. A screen pushed over it without the user
 * asking (Print Status at a print start) does not bury it: it comes back on top.
 */

namespace helix::ui {

class PendingQuestionOverlay : public OverlayBase {
  public:
    /// The question is asked and nothing has answered or withdrawn it.
    [[nodiscard]] bool is_open() const {
        return open_;
    }

    /// The owner takes the question back: closed() reports it as not left.
    void withdraw();

    /// Each opening shows its own content, so no tree is kept.
    bool keep_tree_when_closed() const override {
        return false;
    }
    bool rebuild_safe() const override {
        return true;
    }
    /// A calibration or an edit underneath carries on while the question is up.
    bool keeps_covered_view_running() const override {
        return true;
    }

  protected:
    /// Put the panel up with the content the subclass holds now, over any earlier one.
    bool ask();

    /// The user answered: close. Call before acting on the answer, which may navigate.
    void answer();

    /// The panel left the screen. @p left is true when the user, or a navigation,
    /// walked away from a question nobody had answered.
    virtual void closed(bool left) {
        (void)left;
    }

    void on_deactivating(DeactivateReason reason) override;
    void on_dismissed() override;

  private:
    bool open_ = false;
};

} // namespace helix::ui
