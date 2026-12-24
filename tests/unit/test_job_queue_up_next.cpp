// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_job_queue_up_next.cpp
 * @brief The home panel's "Up next" line and the completion modal's
 * "Start next" secondary.
 *
 * Three layers, each pinned separately:
 *  - the pure pieces: text composition (format_up_next_text /
 *    format_start_next_text) and the tap routing decision
 *    (decide_up_next_tap);
 *  - the subject wiring: JobQueueState publishes the composed strings
 *    settled-before-count, so a count observer never reads a half-updated
 *    line;
 *  - the XML wiring: the completion modal's secondary and the "Up next"
 *    rows follow job_queue_count, and the modal secondary's label follows
 *    job_queue_start_next_text.
 */

#include "ui_panel_print_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/job_queue_state_test_access.h"
#include "../test_helpers/job_queue_subjects_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "job_queue_start.h"
#include "job_queue_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_widget.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// ScopedJobQueueSubjects / status_with: shared test_helpers/job_queue_subjects_fixture.h

lv_obj_t* require_named(lv_obj_t* root, const char* name) {
    REQUIRE(root != nullptr);
    lv_obj_t* found = lv_obj_find_by_name(root, name);
    INFO("looking for widget named '" << name << "'");
    REQUIRE(found != nullptr);
    return found;
}

} // namespace

// XML wiring

TEST_CASE_METHOD(LVGLUITestFixture, "home print status widget shows the up next line while queued",
                 "[job_queue][up_next][print_status_widget][xml]") {
    JobQueueState jqs(nullptr, nullptr);
    ScopedJobQueueSubjects subject_guard;
    jqs.init_subjects();

    // A printing tile with room for the row: it shows while a job waits.
    helix::PrintStatusWidget widget(helix::PrintStatusWidget::kWidgetId);
    std::vector<const char*> attrs = widget.component_attrs();
    lv_obj_t* card = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_print_status", attrs.data()));
    REQUIRE(card != nullptr);
    widget.attach_tile(card, test_screen());
    lv_obj_set_size(card, 400, 400);
    widget.notify_size_changed(8, 8, 400, 400);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(10);

    lv_obj_t* row = require_named(card, "ps_active_up_next");
    lv_obj_t* label = require_named(card, "up_next_label");

    CHECK(lv_obj_is_hidden(row));

    JobQueueStateTestAccess::deliver_status(jqs, status_with(2));
    process_lvgl(10);
    CHECK_FALSE(lv_obj_is_hidden(row));
    CHECK(std::string(lv_label_get_text(label)) == format_up_next_text("file-0", 2));

    JobQueueStateTestAccess::deliver_status(jqs, status_with(0));
    process_lvgl(10);
    CHECK(lv_obj_is_hidden(row));

    widget.detach_tile();
    lv_obj_delete(card);
}
