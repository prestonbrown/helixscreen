// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_pending_question_overlay.h"

#include "ui_nav.h"

#include <utility>

namespace helix::ui {

bool PendingQuestionOverlay::ask() {
    // A panel on top is rebuilt where it stands; any other tree (closing, or
    // covered) is dropped and a new one pushed, which a close already asked for
    // cannot reach.
    if (open_ && get_root() && helix::nav::is_on_top(get_root())) {
        return rebuild();
    }
    if (get_root()) {
        destroy_overlay_ui();
    }
    open_ = show(lv_screen_active());
    return open_;
}

void PendingQuestionOverlay::answer() {
    open_ = false;
    close();
}

void PendingQuestionOverlay::withdraw() {
    if (std::exchange(open_, false)) {
        close();
    }
}

void PendingQuestionOverlay::on_deactivating(DeactivateReason reason) {
    if (reason != DeactivateReason::NavigateAway || !open_) {
        return;
    }
    // Deferred: a push that covered the panel has landed by then, and so has a
    // navigation that took it off the stack, which on_dismissed() reports.
    object_lifetime_.defer("PendingQuestionOverlay::raise", [this]() {
        lv_obj_t* root = get_root();
        if (open_ && root && helix::nav::is_in_stack(root) && !helix::nav::is_on_top(root)) {
            destroy_overlay_ui();
            open_ = show(lv_screen_active());
        }
    });
}

void PendingQuestionOverlay::on_dismissed() {
    closed(std::exchange(open_, false));
}

} // namespace helix::ui
