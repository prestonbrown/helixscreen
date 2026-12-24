// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What every screen that edits a macro from the printer's config shares: reading the config
// as macro_edit::PrinterConfig, the preview's wording for one line, and the checks that stand
// between a preview and a restart.

#include "async_lifetime_guard.h"
#include "macro_edit.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {
class PrinterState;
class IMoonrakerAPI;
} // namespace helix

namespace helix::ui {

/// Reads printer.cfg and every file it includes, which of them Moonraker will not write, and
/// whether SAVE_CONFIG values are staged. @p done gets nullopt when the printer cannot be
/// read. Callbacks follow @p lifetime. @p tag names the caller in logs and callback labels.
void read_printer_config(PrinterState& state, AsyncLifetimeGuard& lifetime, const char* tag,
                         std::function<void(std::optional<macro_edit::PrinterConfig>)> done);

/// Appends "@p head" and each of @p lines indented under it, a blank line between blocks.
void add_text_block(std::string& text, const std::string& head,
                    const std::vector<std::string>& lines);

/// Appends one macro line added, replaced or removed, with where it goes.
void add_macro_edit_text(std::string& text, const macro_edit::MacroEdit& edit);

/// Translated: why a restart has to wait for SAVE_CONFIG.
[[nodiscard]] const char* unsaved_results_text();

/// Runs @p go when a restart is safe now: the printer is reachable, no print holds the
/// machine and no SAVE_CONFIG values are staged (asked again, since a calibration may have
/// staged some since the preview). Otherwise @p refuse gets the translated reason and
/// @p go does not run. @p go gets the API the check was made through.
void when_restart_is_safe(PrinterState& state, AsyncLifetimeGuard& lifetime, const char* tag,
                          std::function<void(IMoonrakerAPI&)> go,
                          std::function<void(const std::string& why)> refuse);

} // namespace helix::ui
