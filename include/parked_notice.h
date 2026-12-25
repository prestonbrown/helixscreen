// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_toast_manager.h"

#include "lvgl.h"

#include <functional>
#include <utility>

namespace helix::ui {

/// The sticky notice a dialog leaves behind when the user closes it unanswered: its
/// Details button asks the owner to show the dialog again. One per owner, so parking
/// twice never shows two. Main thread only; the notice goes with its owner.
class ParkedNotice {
  public:
    /// @p reopen runs on the Details tap while the notice still counts as parked; the
    /// owner calls end() once it is sure to show the dialog.
    explicit ParkedNotice(std::function<void()> reopen) : reopen_(std::move(reopen)) {}
    ~ParkedNotice() {
        end();
    }
    ParkedNotice(const ParkedNotice&) = delete;
    ParkedNotice& operator=(const ParkedNotice&) = delete;

    /// Show the notice titled @p title: it stays until it is used, closed, or end().
    void park(const char* title) {
        end();
        parked_ = true;
        ToastManager::instance().show_with_action(ToastSeverity::WARNING, title, lv_tr("Details"),
                                                  &ParkedNotice::reopen_cb, this, 0,
                                                  &ParkedNotice::closed_cb);
    }

    /// Take the notice down. No-op when none is up.
    void end() {
        if (std::exchange(parked_, false)) {
            ToastManager::instance().hide(&ParkedNotice::reopen_cb, this);
        }
    }

    /// The notice is up: parked, and not used, closed or ended since.
    [[nodiscard]] bool parked() const {
        return parked_;
    }

    /// The notice's X: the user wants neither the dialog nor the notice.
    static void closed_cb(void* self) {
        static_cast<ParkedNotice*>(self)->parked_ = false;
    }

  private:
    /// One function for every notice, so hide() finds the toast by it and the owner.
    static void reopen_cb(void* self) {
        auto* notice = static_cast<ParkedNotice*>(self);
        if (notice->parked_) {
            notice->reopen_();
        }
    }

    std::function<void()> reopen_;
    bool parked_ = false;
};

} // namespace helix::ui
