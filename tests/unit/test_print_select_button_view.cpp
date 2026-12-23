// SPDX-License-Identifier: GPL-3.0-or-later

// Pure decision behind the file detail view's Print button. The panel wiring is covered in
// test_print_select_start_blocked.cpp.

#include "print_select_button_view.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::compute_print_select_button_view;
using helix::ui::PrintSelectButtonInputs;
using helix::ui::PrintSelectButtonMode;

TEST_CASE("button view: the mode and reason for each way the printer can be held",
          "[print_select][button_view][job_queue][file_check]") {
    constexpr auto kPrint = PrintSelectButtonMode::Print;
    constexpr auto kQueue = PrintSelectButtonMode::Queue;
    constexpr const char* kBusy = "Printing: start after this job";
    constexpr const char* kAdding = "Adding to queue";
    struct Row {
        const char* name;
        bool busy, queue, analyzing, checking, committed, adding;
        PrintSelectButtonMode mode;
        const char* reason; // empty: the button is usable
    };
    const Row rows[] = {
        {"idle", false, false, false, false, false, false, kPrint, ""},
        {"held, with job_queue", true, true, false, false, false, false, kQueue, ""},
        {"held, no job_queue", true, false, false, false, false, false, kPrint, kBusy},
        {"analysis ends queue mode, busy wins", true, true, true, false, false, false, kPrint,
         kBusy},
        {"analysis on an idle printer", false, false, true, false, false, false, kPrint,
         "Analyzing data..."},
        {"file check holds Print", false, false, false, true, false, false, kPrint,
         "Checking file…"},
        {"file check never holds a queue add", true, true, false, true, false, false, kQueue, ""},
        // This app's own preparing job holds nothing to queue behind.
        {"start committed, unconfirmed", false, true, false, false, true, false, kPrint, kBusy},
        {"queue add in flight", true, true, false, false, false, true, kQueue, kAdding},
        // An actionable button here would print the very file being queued.
        {"print ended mid-add", false, false, false, false, false, true, kQueue, kAdding},
        {"add in flight outranks busy", true, false, false, false, false, true, kQueue, kAdding},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintSelectButtonInputs in;
        in.machine_busy = row.busy;
        in.job_queue_available = row.queue;
        in.macro_analysis_running = row.analyzing;
        in.file_check_pending = row.checking;
        in.print_start_committed = row.committed;
        in.queue_add_in_flight = row.adding;
        const auto v = compute_print_select_button_view(in);
        CHECK(v.mode == row.mode);
        const std::string reason = v.blocked_reason;
        CHECK(reason.empty() == (row.reason[0] == '\0'));
        CHECK(reason.find(row.reason) == 0);
    }
}
