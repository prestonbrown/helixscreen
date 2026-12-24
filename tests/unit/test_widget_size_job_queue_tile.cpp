// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_job_queue_tile.cpp
 * @brief The job queue tile draws what its ladder promises in each state at each rung:
 * the published verdict and texts, which parts carry HIDDEN, and the re-decision when
 * the queue, the run state or the printer's activity changes.
 *
 * Boxes are the medium-tier home grid's tiles: 1x0.5, 1x1, 2x1 and 2x2 cells. The decision is
 * job_queue_tile_layout.h's and the state is job_queue_tile_state.h's; these tests pin their wiring
 * to the real fonts and XML.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/job_queue_state_test_access.h"
#include "../test_helpers/job_queue_subjects_fixture.h"
#include "../test_helpers/job_queue_tile_seed.h"
#include "../test_helpers/one_line_label.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/tile_boxes.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "job_queue_state.h"
#include "lvgl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/job_queue_widget.h"
#include "system_settings_manager.h"
#include "theme_manager.h"
#include "xml_registration.h"

#include <spdlog/fmt/fmt.h>

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

using test::Box;
using test::kCell;
using test::kFull;
using test::kStrip;
using test::kWide;

struct JobQueueTileFixture : public LVGLUITestFixture, public JobQueueTileSeed {
    JobQueueTileFixture() : JobQueueTileSeed([this] { settle(); }) {
        // The boxes are the medium tier's. A component registers its fonts and px
        // tokens once, so one left registered at another geometry is dropped here and
        // registers again at this one.
        theme_manager_refresh_layout_constants(lv_display_get_default());
        helix::unregister_idle_xml_components();
    }
    ~JobQueueTileFixture() override {
        SystemSettingsManager::instance().set_language("en");
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void settle() {
        drain();
        process_lvgl(30);
    }
    void set_estimate(int seconds) {
        FileMetadata metadata;
        metadata.estimated_time = seconds;
        JobQueueStateTestAccess::deliver_next_metadata(jqs, "file-0.gcode", metadata);
        settle();
    }
};

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o))
            return false;
    }
    return true;
}

bool shown(PanelWidgetHarness<JobQueueWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return shown(obj);
}

/// What the tile draws, as booleans, for comparing against a state's expectation.
struct Parts {
    bool label_row = false;
    bool thumb = false;
    bool detail = false;
    bool more = false;
    bool action_icon = false;
    bool action = false;
    int list_rows = 0;

    bool operator==(const Parts& o) const {
        return label_row == o.label_row && thumb == o.thumb && detail == o.detail &&
               more == o.more && action_icon == o.action_icon && action == o.action &&
               list_rows == o.list_rows;
    }
};

std::ostream& operator<<(std::ostream& os, const Parts& p) {
    return os << "{label_row=" << p.label_row << " thumb=" << p.thumb << " detail=" << p.detail
              << " more=" << p.more << " icon=" << p.action_icon << " action=" << p.action
              << " rows=" << p.list_rows << "}";
}

Parts parts_of(PanelWidgetHarness<JobQueueWidget>& h) {
    Parts p;
    p.label_row = shown(h, "jq_label");
    p.thumb = shown(h, "jq_thumb");
    p.detail = shown(h, "jq_detail") || shown(h, "jq_cell_next");
    p.more = shown(h, "jq_more");
    p.action_icon = shown(h, "jq_action_icon");
    p.action = shown(h, "jq_action");
    for (int i = 0; i < kJobQueueTileListRows; ++i) {
        if (shown(h, fmt::format("jq_after_{}", i).c_str()))
            ++p.list_rows;
    }
    return p;
}

/// The expected parts and rung of one state in the Strip, Cell, Wide and Full boxes, in
/// that order. A state whose content is small enough draws a larger rung in a smaller box.
struct Expect {
    Parts at[4];
    SizeRung rung[4] = {SizeRung::Strip, SizeRung::Cell, SizeRung::Wide, SizeRung::Full};
};

/// @p check_rung is false for the quiet states, whose rung follows their caption's width.
void check_parts(PanelWidgetHarness<JobQueueWidget>& h, const Expect& expect,
                 bool check_rung = true) {
    const Box boxes[] = {kStrip, kCell, kWide, kFull};
    for (int i = 0; i < 4; ++i) {
        INFO(boxes[i].w << "x" << boxes[i].h);
        h.resize(1, 1, boxes[i].w, boxes[i].h);
        if (check_rung)
            CHECK(subject_int("job_queue_tile_rung") == static_cast<int>(expect.rung[i]));
        CHECK(parts_of(h) == expect.at[i]);
    }
}

constexpr Parts parts(bool label_row, bool thumb, bool detail, bool more, bool icon, bool action,
                      int rows) {
    return Parts{label_row, thumb, detail, more, icon, action, rows};
}

} // namespace

TEST_CASE_METHOD(JobQueueTileFixture, "job queue tile: a waiting job at each rung",
                 "[widget_size][job_queue]") {
    deliver(3);
    set_estimate(3600);
    PanelWidgetHarness<JobQueueWidget> h(test_screen(), "job_queue");
    h.resize(1, 1, kWide.w, kWide.h);
    CHECK(subject_int("job_queue_tile_state") ==
          static_cast<int>(JobQueueTileState::WaitingForStart));
    CHECK(subject_int("job_queue_tile_action") == static_cast<int>(JobQueueTileAction::StartNext));
    CHECK(subject_text("job_queue_tile_hero") == "file-0");
    CHECK(subject_text("job_queue_tile_detail") == "1h");
    CHECK(subject_text("job_queue_tile_more") == "+2 more");
    CHECK(subject_text("job_queue_tile_count") == "3");
    // Full lists both following jobs, so "+N more" has nothing left to count.
    check_parts(h, {{parts(false, false, false, false, true, false, 0),
                     parts(false, false, false, true, false, true, 0),
                     parts(false, true, true, true, false, true, 0),
                     parts(false, true, true, false, false, true, 2)}});
    h.resize(1, 1, kStrip.w, kStrip.h);
    CHECK(shown(h, "jq_count"));
    CHECK_FALSE(shown(h, "jq_hero"));
    h.resize(1, 1, kCell.w, kCell.h);
    const std::string cell_action = subject_text("job_queue_tile_action_text");
    CHECK_FALSE(cell_action.empty());
    h.resize(1, 1, kWide.w, kWide.h);
    CHECK_FALSE(subject_text("job_queue_tile_action_text").empty());
    CHECK(subject_text("job_queue_tile_action_text") !=
          cell_action); // the wide rung adds the bed note
}

TEST_CASE_METHOD(JobQueueTileFixture,
                 "job queue tile: queue state and print end redraw without a count change",
                 "[widget_size][job_queue]") {
    set_automatic(true);
    set_print_active(true);
    deliver(3, "paused");
    PanelWidgetHarness<JobQueueWidget> h(test_screen(), "job_queue");
    h.resize(1, 1, kWide.w, kWide.h);
    REQUIRE(subject_int("job_queue_tile_state") == static_cast<int>(JobQueueTileState::Printing));
    CHECK(subject_text("job_queue_tile_detail") == "Next: file-0");

    deliver(3, "ready");
    CHECK(subject_int("job_queue_tile_state") == static_cast<int>(JobQueueTileState::AutoNext));
    CHECK(subject_int("job_queue_tile_show_auto") == 1);
    CHECK(subject_int("job_queue_tile_action") == 0);

    set_print_active(false);
    CHECK(subject_int("job_queue_tile_state") ==
          static_cast<int>(JobQueueTileState::WaitingForStart));
    CHECK(subject_int("job_queue_tile_action") == 1);
    CHECK(shown(h, "jq_action"));
}

TEST_CASE_METHOD(JobQueueTileFixture,
                 "job queue tile: a 90-character filename stays on one line above its button",
                 "[widget_size][job_queue]") {
    JobQueueStatus status;
    status.queue_state = "ready";
    status.queued_jobs.push_back({"job-1", std::string(90, 'a') + ".gcode", 1000.0, 30.0});
    JobQueueStateTestAccess::deliver_status(jqs, status);
    settle();

    PanelWidgetHarness<JobQueueWidget> h(test_screen(), "job_queue");
    lv_area_t content;
    h.resize(1, 1, kWide.w, kWide.h);
    REQUIRE(subject_int("job_queue_tile_rung") == static_cast<int>(SizeRung::Wide));
    lv_obj_t* hero = h.child("jq_hero");
    REQUIRE(hero != nullptr);
    CHECK(helix::test::held_to_one_line(hero));
    lv_obj_get_content_coords(h.root(), &content);
    lv_area_t box;
    lv_obj_get_coords(hero, &box);
    CHECK(box.x2 <= content.x2);

    // A Cell wraps the name to two lines and cuts the rest with an ellipsis.
    h.resize(1, 1, kCell.w, kCell.h);
    REQUIRE(subject_int("job_queue_tile_rung") == static_cast<int>(SizeRung::Cell));
    lv_obj_t* name = h.child("jq_cell_name");
    REQUIRE(name != nullptr);
    REQUIRE(shown(name));
    CHECK_FALSE(shown(h, "jq_hero"));
    const std::string cut = subject_text("job_queue_tile_cell_name");
    const std::string ellipsis = "…";
    REQUIRE(cut.size() > ellipsis.size());
    CHECK(cut.substr(cut.size() - ellipsis.size()) == ellipsis);
    const lv_font_t* font = lv_obj_get_style_text_font(name, LV_PART_MAIN);
    CHECK(lv_obj_get_height(name) == 2 * lv_font_get_line_height(font));
    lv_obj_get_coords(name, &box);
    lv_obj_get_content_coords(h.root(), &content);
    CHECK(box.y2 <= content.y2);

    h.resize(1, 1, kStrip.w, kStrip.h);
    lv_obj_t* icon = h.child("jq_action_icon");
    REQUIRE(icon != nullptr);
    REQUIRE(shown(icon));
    lv_obj_get_content_coords(h.root(), &content);
    lv_area_t icon_box;
    lv_obj_get_coords(icon, &icon_box);
    CHECK(icon_box.x2 <= content.x2);
}

TEST_CASE_METHOD(JobQueueTileFixture,
                 "job queue tile: activating two copies fetches the queue once",
                 "[widget_size][job_queue][multi_instance]") {
    PanelWidgetHarness<JobQueueWidget> first(test_screen(), "job_queue");
    PanelWidgetHarness<JobQueueWidget> second(test_screen(), "job_queue:2");

    // A queue state that asks the mock Moonraker, installed for the activations only.
    MoonrakerClientMock client;
    MoonrakerAPI api(client, get_printer_state());
    JobQueueState asking(&api, &client);
    struct Installed {
        JobQueueState* restore;
        explicit Installed(JobQueueState* state, JobQueueState* previous) : restore(previous) {
            set_job_queue_state(state);
        }
        ~Installed() {
            set_job_queue_state(restore);
        }
    } installed(&asking, &jqs);

    const int before = client.call_count("server.job_queue.status");
    first.widget().on_activate();
    second.widget().on_activate();
    drain();
    CHECK(client.call_count("server.job_queue.status") == before + 1);

    // The next activation asks again.
    first.widget().on_activate();
    drain();
    CHECK(client.call_count("server.job_queue.status") == before + 2);
}
