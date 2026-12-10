// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_print_exclude_object_manager.h"

#include "moonraker_error.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::PrintExcludeObjectManager;

/// Friend-class test accessor (L065 / scripts/code_lint.sh): keeps production
/// headers free of `_for_testing` methods while letting tests drive the
/// awaiting-confirmation set and RPC-error branch directly.
class PrintExcludeObjectManagerTestAccess {
  public:
    static void add_awaiting_confirmation(PrintExcludeObjectManager& m, const std::string& name) {
        m.awaiting_confirmation_.insert(name);
    }

    static bool is_awaiting_confirmation(const PrintExcludeObjectManager& m,
                                         const std::string& name) {
        return m.awaiting_confirmation_.count(name) > 0;
    }

    static void handle_rpc_error(PrintExcludeObjectManager& m, const std::string& object_name,
                                 const MoonrakerError& err) {
        m.on_exclude_rpc_error(object_name, err);
    }

    /// The user confirms excluding @p name: its undo window opens.
    static void confirm_exclude(PrintExcludeObjectManager& m, const std::string& name) {
        m.pending_exclude_object_ = name;
        m.handle_exclude_confirmed();
    }

    /// The undo window runs out now instead of after its full length.
    static void expire_undo_window(PrintExcludeObjectManager& m) {
        REQUIRE(m.exclude_undo_timer_ != nullptr);
        lv_timer_ready(m.exclude_undo_timer_);
        lv_timer_handler();
    }
};
