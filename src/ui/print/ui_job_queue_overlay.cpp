// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_job_queue_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_nav.h"
#include "ui_panel_print_select.h"
#include "ui_row_text.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/gcode_filename.h"
#include "core/observer_factory.h"
#include "i_moonraker_api.h"
#include "job_queue_state.h"
#include "printer_state.h"
#include "standing_print_options.h"
#include "system/usage_actions.h"

#include <lvgl/lvgl.h>
#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
// Per-row data for click and delete callbacks
struct RowData {
    char* job_id;
    char* filename;
};

// NOTE: this site owns TWO strings behind one pointer, so it cannot use
// helix::ui::set_owned_user_string() (single char* slot). It keeps its own
// allocator, but with the same contract: every lv_malloc is checked and a
// partial allocation is rolled back rather than left half-built.
RowData* make_row_data(const std::string& job_id, const std::string& filename) {
    auto* rd = static_cast<RowData*>(lv_malloc(sizeof(RowData)));
    if (!rd) {
        spdlog::error("[JobQueueOverlay] Failed to allocate row data for '{}'", filename);
        return nullptr;
    }
    rd->job_id = static_cast<char*>(lv_malloc(job_id.size() + 1));
    rd->filename = static_cast<char*>(lv_malloc(filename.size() + 1));
    if (!rd->job_id || !rd->filename) {
        spdlog::error("[JobQueueOverlay] Failed to allocate row strings for '{}'", filename);
        lv_free(rd->job_id);
        lv_free(rd->filename);
        lv_free(rd);
        return nullptr;
    }
    std::memcpy(rd->job_id, job_id.c_str(), job_id.size() + 1);
    std::memcpy(rd->filename, filename.c_str(), filename.size() + 1);
    return rd;
}

void free_row_data(RowData* rd) {
    if (!rd)
        return;
    lv_free(rd->job_id);
    lv_free(rd->filename);
    lv_free(rd);
}
} // namespace

namespace helix {

bool JobQueueOverlay::row_callbacks_registered_ = false;

JobQueueOverlay::JobQueueOverlay() = default;

JobQueueOverlay::~JobQueueOverlay() = default;

void JobQueueOverlay::register_callbacks() {
    register_row_callbacks();
    register_xml_callbacks({{"on_jq_toggle_queue", [](lv_event_t* e) {
                                 if (auto* self = from_event<JobQueueOverlay>(e)) {
                                     self->toggle_queue();
                                 }
                             }}});
}

void JobQueueOverlay::register_row_callbacks() {
    if (row_callbacks_registered_)
        return;

    // job_queue_row: the row starts its job, its trash icon removes it. Both
    // read the RowData the row carries in user_data.
    lv_xml_register_event_cb(nullptr, "on_jq_row_start", [](lv_event_t* e) {
        auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        auto* rd = static_cast<RowData*>(lv_obj_get_user_data(row));
        auto* self = OverlayBase::from_event<JobQueueOverlay>(e);
        if (rd && self) {
            self->start_job(rd->job_id, rd->filename);
        }
    });

    lv_xml_register_event_cb(nullptr, "on_jq_row_delete", [](lv_event_t* e) {
        auto* icon = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        auto* rd = static_cast<RowData*>(lv_obj_get_user_data(lv_obj_get_parent(icon)));
        auto* self = OverlayBase::from_event<JobQueueOverlay>(e);
        if (rd && self) {
            self->remove_job(rd->job_id);
        }
    });

    row_callbacks_registered_ = true;
}

bool JobQueueOverlay::open(lv_obj_t* parent) {
    auto* jqs = get_job_queue_state();
    if (jqs) {
        jqs->fetch();
    }

    return show(parent);
}

void JobQueueOverlay::before_show() {
    auto* count_subj = lv_xml_get_subject(nullptr, "job_queue_count");
    auto* jqs = get_job_queue_state();
    if (count_subj) {
        count_observer_ = helix::ui::observe<int>(
            count_subj, this,
            [](JobQueueOverlay* self, int /*count*/) {
                // Defer rebuild (#80) AND use safe_clean_children inside
                // populate_job_list (#776): lifetime_.defer moves the rebuild
                // off the observer callback's stack, and safe_clean_children
                // escapes UpdateQueue::process_pending() so sync lv_obj_clean()
                // can't corrupt LVGL's event linked list.
                if (!self->list_rebuild_pending_) {
                    self->list_rebuild_pending_ = true;
                    self->lifetime_.defer("JobQueueOverlay::rebuild", [self]() {
                        self->list_rebuild_pending_ = false;
                        if (self->is_visible()) {
                            self->populate_job_list();
                        }
                    });
                }
            },
            jqs ? jqs->get_subjects_lifetime() : SubjectLifetime{});
    }

    populate_job_list();
}

void JobQueueOverlay::on_activate() {
    OverlayBase::on_activate();
    // A panel over this one (Print Status, the file view) or a sleeping screen paused the
    // observer's rebuilds, and a rebuild queued before the cover never ran: the list
    // is rebuilt from the queue as it is now.
    list_rebuild_pending_ = false;
    populate_job_list();
}

void JobQueueOverlay::on_dismissed() {
    count_observer_ = {};
    list_rebuild_pending_ = false;
}

void JobQueueOverlay::on_ui_destroyed() {
    count_observer_ = {};
    list_rebuild_pending_ = false;
}

void JobQueueOverlay::populate_job_list() {
    // queue_empty_state binds job_queue_count.
    auto* list = lv_obj_find_by_name(get_root(), "queue_job_list");

    if (!list)
        return;

    lv_obj_update_layout(list);
    helix::ui::safe_clean_children(list);

    auto* jqs = get_job_queue_state();
    if (!jqs || !jqs->is_loaded() || jqs->get_jobs().empty()) {
        return;
    }

    const auto& jobs = jqs->get_jobs();

    for (const auto& job : jobs) {
        std::string display_name =
            helix::gcode::strip_slicer_suffix(helix::gcode::get_filename_basename(job.filename));
        helix::gcode::note_displayed_filename(display_name);

        std::string queued;
        if (job.time_in_queue > 0) {
            int mins = static_cast<int>(job.time_in_queue / 60);
            int hours = mins / 60;
            mins = mins % 60;
            if (hours > 0) {
                queued = fmt::format(lv_tr("Queued {}h {}m ago"), hours, mins);
            } else if (mins > 0) {
                queued = fmt::format(lv_tr("Queued {}m ago"), mins);
            } else {
                queued = lv_tr("Just queued");
            }
        }

        const char* attrs[] = {
            "queued_text", queued.c_str(), "hide_queued", queued.empty() ? "true" : "false",
            nullptr,
        };
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(list, "job_queue_row", attrs));
        if (!row) {
            continue;
        }
        helix::ui::set_row_label_text(row, "job_filename", display_name.c_str());

        attach_row_data(row, job.job_id, job.filename);
    }
}

void JobQueueOverlay::attach_row_data(lv_obj_t* row, const std::string& job_id,
                                      const std::string& filename) {
    // Job data for the row's start and delete callbacks, freed with the row.
    auto* row_data = make_row_data(job_id, filename);
    lv_obj_set_user_data(row, row_data);
    lv_obj_add_event_cb(
        row,
        [](lv_event_t* e) {
            auto* rd = static_cast<RowData*>(lv_event_get_user_data(e));
            free_row_data(rd);
        },
        LV_EVENT_DELETE, row_data);
}

void JobQueueOverlay::toggle_queue() {
    auto* api = get_moonraker_api();
    if (!api)
        return;

    auto* jqs = get_job_queue_state();
    if (!jqs)
        return;

    const bool is_paused = jqs->run_state() == helix::QueueRunState::Paused;
    // The toggle is the printer's, whether or not the panel is still open: its answer
    // refreshes the shared queue, so it outlives the screen.
    auto token = object_lifetime_.token();

    auto on_success = [token, this]() {
        token.defer("JobQueueOverlay::toggle_queue", [this]() {
            auto* jqs2 = get_job_queue_state();
            if (jqs2)
                jqs2->fetch();
        });
    };

    auto on_error = [](const MoonrakerError& err) {
        spdlog::warn("[JobQueueOverlay] Queue toggle failed: {}", err.message);
    };

    if (is_paused) {
        // Moonraker starts the next queued file by itself: the job history adds next is
        // this screen's. An empty queue starts nothing, so it leaves no note. A refused
        // start takes the note back; a lost answer says nothing.
        const bool starts_a_job = !jqs->get_jobs().empty();
        if (starts_a_job) {
            helix::screen_start_ledger().note_any();
        }
        api->queue().start_queue(on_success, [on_error, starts_a_job](const MoonrakerError& err) {
            if (starts_a_job && !err.is_transport_loss()) {
                helix::screen_start_ledger().withdraw_any();
            }
            on_error(err);
        });
    } else {
        api->queue().pause_queue(on_success, on_error);
    }
}

void JobQueueOverlay::remove_job(const std::string& job_id) {
    auto* api = get_moonraker_api();
    if (!api)
        return;

    spdlog::info("[JobQueueOverlay] Removing job: {}", job_id);

    auto token = object_lifetime_.token();
    api->queue().remove_jobs(
        {job_id},
        [token, this]() {
            token.defer("JobQueueOverlay::remove_job", [this]() {
                // Fetch refreshed data — count observer will auto-rebuild the list
                auto* jqs = get_job_queue_state();
                if (jqs)
                    jqs->fetch();
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[JobQueueOverlay] Remove job failed: {}", err.message);
        });
}

void JobQueueOverlay::start_job(const std::string& job_id, const std::string& filename) {
    auto* api = get_moonraker_api();
    if (!api)
        return;

    // The row may be older than the queue: a job that left it must not be opened.
    auto* jqs = get_job_queue_state();
    const bool still_queued =
        jqs && std::any_of(jqs->get_jobs().begin(), jqs->get_jobs().end(),
                           [&](const JobQueueEntry& job) { return job.job_id == job_id; });
    if (!still_queued) {
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("That job is no longer in the queue."), 3000);
        populate_job_list();
        return;
    }

    spdlog::info("[JobQueueOverlay] Starting queued job {}: {}", job_id, filename);
    helix::usage::count(helix::usage::Action::JobQueueStarted);

    // The start walks the print select panel's entry point: the busy guard,
    // the saved option states and the printer-stopping command check all
    // live in the detail-view pipeline every manual Print tap already uses,
    // and the queue entry is deleted only once the printer confirms the
    // start. Leaving first returns the user to the panel the job opens on.
    helix::nav::go_back_then("JobQueueOverlay::start", [api, job_id, filename]() {
        get_print_select_panel(get_printer_state(), api)
            ->start_queued_job(JobQueueEntry{job_id, filename, 0.0, 0.0});
    });
}

} // namespace helix
