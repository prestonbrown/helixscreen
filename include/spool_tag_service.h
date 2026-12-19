// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What ties the app's SpoolTagController (controller()) to the session: its subjects, the
// lease renewal timer, the RPC path through the api and the slot commit through AmsState.
// Main thread only.

#include "core/observer_guard.h"
#include "local_spool_export.h"
#include "spool_tag_controller.h"

#include <lvgl.h>

namespace helix {
class IMoonrakerAPI;
} // namespace helix

namespace helix::spool_tags {

/// spool_tags_available (1 while a source this build talks to is on the printer) and
/// spool_tags_version (bumps once per update-queue drain after any change).
void init_subjects();

/// spool_source_available: 1 while spool_source_kind() is not None. The spool panel's
/// openers bind to it.
[[nodiscard]] lv_subject_t* spool_source_available_subject();

/// What the reader row says: the reader's name when connected, else why there is none.
[[nodiscard]] std::string reader_status_text(const ScanState& state);

/// What the Spoolman settings row for copying local spools says: the count to copy, the
/// progress, or how the last copy ended. Empty while hidden. The row binds to
/// spool_export_shown (1 while there is something to show) and spool_export_text.
[[nodiscard]] std::string export_row_text(const LocalSpoolExportView& view);
void deinit_subjects();
[[nodiscard]] lv_subject_t* available_subject();
[[nodiscard]] lv_subject_t* version_subject();
[[nodiscard]] SubjectLifetime subjects_lifetime();

/// A printer's discovery finished: talk to its source through @p api, and take the
/// Sender role when this instance has it. Run again after a reconnect to the same printer,
/// it keeps what the spool registry had yet to hear. The api outlives the session: detach_printer()
/// runs before it is destroyed.
void attach_printer(IMoonrakerAPI& api);
/// The printer goes (a switch, a new address, shutdown): give the lease back, stop sending,
/// and refuse any call through a spool source still held.
void detach_printer();

} // namespace helix::spool_tags
