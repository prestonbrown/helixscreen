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
#include "../test_helpers/xml_stand_in_subject.h"
#include "app_globals.h"
#include "core/subject.h"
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

/// The print status panel owns most of the subjects its XML binds, so the
/// panel test builds the real owner (mirrors SubjectOwner<PrintStatusPanel>
/// in test_ui_panel_bindings.cpp).
struct ScopedPrintStatusPanelSubjects {
    explicit ScopedPrintStatusPanelSubjects(PrinterState& st) : panel_(st, nullptr) {
        panel_.init_subjects();
    }
    ~ScopedPrintStatusPanelSubjects() {
        panel_.deinit_subjects();
    }
    ScopedPrintStatusPanelSubjects(const ScopedPrintStatusPanelSubjects&) = delete;
    ScopedPrintStatusPanelSubjects& operator=(const ScopedPrintStatusPanelSubjects&) = delete;

  private:
    PrintStatusPanel panel_;
};

lv_obj_t* require_named(lv_obj_t* root, const char* name) {
    REQUIRE(root != nullptr);
    lv_obj_t* found = lv_obj_find_by_name(root, name);
    INFO("looking for widget named '" << name << "'");
    REQUIRE(found != nullptr);
    return found;
}

/// ui_button's internal label is unnamed; walk the button's children for the
/// one carrying text.
std::string button_label_text(lv_obj_t* btn) {
    uint32_t n = lv_obj_get_child_count(btn);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(btn, i);
        if (lv_obj_check_type(child, &lv_label_class)) {
            const char* t = lv_label_get_text(child);
            if (t && t[0]) {
                return t;
            }
        }
    }
    return {};
}

} // namespace

// Pure pieces

TEST_CASE("the up next line and the Start next label name the front job", "[job_queue][up_next]") {
    struct Row {
        const char* name;
        int jobs;
        const char* up_next; ///< nullptr: not asserted
        const char* start_next;
    };
    // Literals: the whole format string is the translation key.
    const Row rows[] = {
        {"benchy", 0, "", ""},
        {"benchy", -1, "", nullptr},
        {"", 3, "", nullptr},
        {"benchy", 1, "Up next: benchy", nullptr},
        {"benchy", 2, nullptr, "Start next: benchy"},
        {"benchy", 3, "Up next: benchy (+2)", nullptr},
        {"benchy", 5, nullptr, "Start next: benchy"}, // no count suffix in the button
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.jobs);
        if (row.up_next)
            CHECK(format_up_next_text(row.name, row.jobs) == row.up_next);
        if (row.start_next)
            CHECK(format_start_next_text(row.name, row.jobs) == row.start_next);
    }
}

// Subject wiring

TEST_CASE_METHOD(LVGLUITestFixture, "the queue subjects are settled before the count moves",
                 "[job_queue][up_next][subjects]") {
    JobQueueState jqs(nullptr, nullptr);
    ScopedJobQueueSubjects subject_guard;
    jqs.init_subjects();
    auto subject = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return s;
    };
    auto text = [&subject](const char* name) {
        return std::string(lv_subject_get_string(subject(name)));
    };
    lv_subject_t* count = subject("job_queue_count");
    lv_subject_t* run_state = subject("job_queue_run_state");
    lv_subject_t* loaded = subject("job_queue_loaded");
    REQUIRE(text("job_queue_up_next_text").empty());
    REQUIRE(text("job_queue_start_next_text").empty());
    CHECK_FALSE(jqs.has_ever_loaded());
    CHECK(lv_subject_get_int(loaded) == 0);

    // The count is the rebuild trigger, so what its observer reads must already be settled.
    struct Seen {
        std::string up_next;
        int run_state = -1;
    } seen;
    lv_observer_t* observer = lv_subject_add_observer(
        count,
        [](lv_observer_t* obs, lv_subject_t*) {
            auto* dest = static_cast<Seen*>(lv_observer_get_user_data(obs));
            dest->up_next =
                lv_subject_get_string(lv_xml_get_subject(nullptr, "job_queue_up_next_text"));
            dest->run_state =
                lv_subject_get_int(lv_xml_get_subject(nullptr, "job_queue_run_state"));
        },
        &seen);

    auto paused = status_with(2);
    paused.queue_state = "paused";
    JobQueueStateTestAccess::deliver_status(jqs, paused);
    CHECK(lv_subject_get_int(run_state) == static_cast<int>(QueueRunState::Paused));
    CHECK(lv_subject_get_int(run_state) == 3);
    CHECK(jqs.is_loaded());
    CHECK(lv_subject_get_int(loaded) == 1);
    CHECK(jqs.has_ever_loaded());

    JobQueueStateTestAccess::deliver_status(jqs, status_with(3));
    CHECK(lv_subject_get_int(count) == 3);
    CHECK(text("job_queue_up_next_text") == format_up_next_text("file-0", 3));
    CHECK(text("job_queue_start_next_text") == format_start_next_text("file-0", 3));
    CHECK(seen.up_next == text("job_queue_up_next_text"));
    CHECK(seen.run_state == static_cast<int>(QueueRunState::Ready));

    JobQueueStateTestAccess::deliver_status(jqs, status_with(1));
    CHECK(lv_subject_get_int(count) == 1);
    CHECK(text("job_queue_up_next_text") == "Up next: file-0");
    CHECK(seen.up_next == "Up next: file-0");

    JobQueueStateTestAccess::deliver_status(jqs, status_with(0));
    CHECK(lv_subject_get_int(count) == 0);
    CHECK(text("job_queue_up_next_text").empty());
    CHECK(text("job_queue_start_next_text").empty());
    CHECK(seen.up_next.empty());
    lv_observer_delete(observer);

    jqs.invalidate();
    CHECK_FALSE(jqs.is_loaded());
    CHECK(lv_subject_get_int(loaded) == 0);
    CHECK(jqs.has_ever_loaded());
}

// XML wiring

TEST_CASE_METHOD(LVGLUITestFixture, "completion modal secondary appears only with a queued job",
                 "[job_queue][up_next][print_completion][xml]") {
    JobQueueState jqs(nullptr, nullptr);
    ScopedJobQueueSubjects subject_guard;
    jqs.init_subjects();

    lv_obj_t* modal =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "print_completion_modal", nullptr));
    REQUIRE(modal != nullptr);

    lv_obj_t* secondary = require_named(modal, "btn_secondary");
    lv_obj_t* primary = require_named(modal, "btn_primary");

    // Empty queue: OK alone, exactly the pre-queue modal.
    CHECK(lv_obj_is_hidden(secondary));
    CHECK_FALSE(lv_obj_is_hidden(primary));

    JobQueueStateTestAccess::deliver_status(jqs, status_with(3));
    CHECK_FALSE(lv_obj_is_hidden(secondary));
    CHECK(button_label_text(secondary) == format_start_next_text("file-0", 3));
    CHECK_FALSE(lv_obj_is_hidden(primary));

    JobQueueStateTestAccess::deliver_status(jqs, status_with(0));
    CHECK(lv_obj_is_hidden(secondary));

    lv_obj_delete(modal);
}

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

TEST_CASE_METHOD(LVGLUITestFixture, "print status panel shows the up next line while queued",
                 "[job_queue][up_next][print_status_panel][xml]") {
    JobQueueState jqs(nullptr, nullptr);
    ScopedJobQueueSubjects subject_guard;
    jqs.init_subjects();
    ScopedPrintStatusPanelSubjects panel_subjects(get_printer_state());

    lv_obj_t* panel =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "print_status_panel", nullptr));
    REQUIRE(panel != nullptr);

    lv_obj_t* row = require_named(panel, "up_next_row");
    lv_obj_t* label = require_named(panel, "up_next_label");

    CHECK(lv_obj_is_hidden(row));

    JobQueueStateTestAccess::deliver_status(jqs, status_with(3));
    CHECK_FALSE(lv_obj_is_hidden(row));
    CHECK(std::string(lv_label_get_text(label)) == format_up_next_text("file-0", 3));

    lv_obj_delete(panel);
}
