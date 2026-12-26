// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_error.h"
#include "ams_lane_nouns.h"
#include "app_globals.h"
#include "config.h"
#include "display_numbering.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "moonraker_api.h"
#include "notice.h"
#include "pause_cause.h"
#include "print_start_inputs.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "snapmaker_resume.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <lvgl.h>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

void AmsBackendSnapmaker::prepare_for_resume(int slot_index, ResumeReadyCallback on_ready) {
    // Resolve target slot. Caller passes -1 when they don't know which tool
    // is active — fall back to system_info_.current_tool.
    int slot = slot_index;
    bool sensor_present = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slot < 0) {
            slot = system_info_.current_slot;
        }
        if (slot >= 0 && slot < kNumTools) {
            // A sensor the user turned off reports no runout, so its reading holds nothing back.
            sensor_present = sensor_filament_present_[slot] || channel_snapshots_[slot].sensor_off;
        }
    }

    // Every path classifies the pause first: a Terminal one writes nothing (#991).
    helix::PauseSignals sig;
    sig.exception_id = get_printer_state().print_state().get_print_exception_id();
    sig.exception_code = get_printer_state().print_state().get_print_exception_code();
    // The firmware's own pauses give the reason in exception.message, not print_stats.message.
    sig.message = get_printer_state().print_state().get_print_exception_message();
    if (sig.message.empty()) {
        sig.message =
            lv_subject_get_string(get_printer_state().print_state().get_print_message_subject());
    }
    sig.sdcard_active = get_printer_state().print_state().is_sdcard_active();
    sig.runout_tripped = !sensor_present;
    if (helix::classify_pause(sig, helix::snapmaker_terminal_matchers()) ==
        helix::PauseCause::Terminal) {
        spdlog::warn("{} prepare_for_resume: classified Terminal — surfacing restart UX",
                     backend_log_tag());
        if (on_ready) {
            // snapmaker_terminal_matchers() currently recognizes one terminal
            // cause (dirty bed), so a single fixed reason covers every match.
            on_ready(AmsErrorHelper::resume_requires_restart(
                "classify_pause: Terminal",
                lv_tr("The bed was reported dirty, so this print cannot resume.")));
        }
        return;
    }

    // A feed still moving on the head (started from the printer's own screen, say): RESUME would
    // extrude into it, and a refeed would race it.
    if (slot >= 0 && slot < kNumTools) {
        ChannelSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = channel_snapshots_[slot];
        }
        if (feeder_serves_head(snap) && helix::snapmaker::channel_state_in_progress(snap.state)) {
            spdlog::warn("{} prepare_for_resume: tool {} feeder is mid-operation ('{}') — "
                         "refusing RESUME",
                         backend_log_tag(), slot, snap.state);
            if (on_ready) {
                on_ready(AmsErrorHelper::busy(snap.state));
            }
            return;
        }
    }

    // The switch cannot vouch for a failed load. Resume retries it on the head it resumes on; any
    // other head has to be loaded first, or loading it would leave it picked up when RESUME runs.
    // A head fed past its feeder never reaches load_finish.
    int unconfirmed = -1;
    bool may_refeed = false;
    bool hand_fed = false;
    bool feeder_empty = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hand_fed = slot >= 0 && slot < kNumTools && loads_by_hand_locked(slot);
        if (hand_fed && sensor_filament_present_[slot]) {
            load_unconfirmed_[slot] = false;
        }
        unconfirmed = unconfirmed_load_head_locked(slot);
        may_refeed = slot >= 0 && slot < kNumTools && !hand_fed && resume_may_refeed_locked(slot);
        feeder_empty = may_refeed && feeder_serves_head(channel_snapshots_[slot]) &&
                       channel_snapshots_[slot].sensor_enabled && feed_presence_seen_[slot] &&
                       !port_sensor_filament_present_[slot];
    }
    if (feeder_empty && !sensor_present) {
        // FEED_AUTO answers a PRINTING=1 load OK without feeding while the port is empty.
        spdlog::warn("{} prepare_for_resume: tool {} ran out and its feeder is empty — refusing "
                     "RESUME",
                     backend_log_tag(), slot);
        if (on_ready) {
            on_ready(AmsError(
                AmsResult::COMMAND_FAILED, "runout: feeder empty",
                helix::ui::tool_label_in_form(tool_noun(), display_tool_number_style(),
                                              // HEAD_LABEL_OK: Snapmaker's tools are its heads
                                              helix::ui::tool_label(slot), slot,
                                              helix::ui::ToolLabelForm::Full) +
                    ": " + lv_tr("Filament runout"),
                fmt::format(
                    fmt::runtime(lv_tr("Push new filament into {}, then tap Resume.")),
                    AmsErrorHelper::position_label(helix::lane_noun_for(*this, slot), slot))));
        }
        return;
    }
    if (unconfirmed >= 0 && unconfirmed == slot && may_refeed) {
        spdlog::warn("{} prepare_for_resume: tool {} last load unconfirmed — retrying it "
                     "before RESUME",
                     backend_log_tag(), slot);
        run_runout_refeed(slot, std::move(on_ready));
        return;
    }
    if (unconfirmed >= 0) {
        spdlog::warn("{} prepare_for_resume: tool {} last load unconfirmed — refusing RESUME "
                     "on tool {}",
                     backend_log_tag(), unconfirmed, slot);
        if (on_ready) {
            on_ready(unconfirmed_load_error(unconfirmed, "load unconfirmed, not refed here",
                                            /*retry_on_resume=*/false));
        }
        return;
    }

    if (slot >= 0 && slot < kNumTools && !sensor_present) {
        // No record repair after a runout: the user may have loaded a different spool. The
        // firmware's refusal and classify_error() answer there.
        if (!may_refeed) {
            spdlog::warn("{} prepare_for_resume: tool {} ran out and this backend does not "
                         "refeed it — refusing RESUME",
                         backend_log_tag(), slot);
            if (on_ready) {
                on_ready(
                    AmsError(AmsResult::COMMAND_FAILED, "runout: refeed left to the user",
                             helix::ui::tool_label_in_form(tool_noun(), display_tool_number_style(),
                                                           helix::ui::tool_label(slot), slot,
                                                           helix::ui::ToolLabelForm::Full) +
                                 ": " + lv_tr("Filament runout"),
                             hand_fed ? lv_tr("Push filament into the toolhead by hand, then tap "
                                              "Resume.")
                                      : lv_tr("Load it in the filament panel, then tap Resume.")));
            }
            return;
        }
        run_runout_refeed(slot, std::move(on_ready));
        return;
    }

    if (slot >= 0 && slot < kNumTools) {
        ChannelSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = channel_snapshots_[slot];
        }
        // The motion sensor reads present partway through a load that then fails, and RESUME would
        // extrude into that jam, so the feeder's failure outranks it.
        if (!hand_fed && feeder_serves_head(snap) && feed_failure_reported(snap)) {
            spdlog::warn("{} prepare_for_resume: tool {} sensor reads present but the feeder "
                         "reads '{}' (error '{}') — {} before RESUME",
                         backend_log_tag(), slot, snap.state, snap.error,
                         may_refeed ? "loading" : "refusing");
            if (may_refeed) {
                run_runout_refeed(slot, std::move(on_ready));
            } else if (on_ready) {
                on_ready(unconfirmed_load_error(slot, "feeder has not confirmed a load",
                                                /*retry_on_resume=*/false));
            }
            return;
        }
    }

    if (slot < 0 || slot >= kNumTools) {
        spdlog::debug("{} prepare_for_resume: no active tool", backend_log_tag());
    } else {
        // Klipper's motion sensor reads filament — RESUME can clear its own
        // exception once extrusion resumes.
        spdlog::info("{} prepare_for_resume: tool {} sensor reports filament present, "
                     "skipping recovery",
                     backend_log_tag(), slot);
    }
    // The firmware refuses RESUME for a used head whose record names no type: a spool with no tag
    // whose material was set only here. A write is allowed while paused.
    std::vector<std::pair<int, std::string>> repairs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        repairs = resume_record_repairs_locked(slot);
    }
    send_resume_repairs_then(std::move(repairs), [on_ready]() {
        if (on_ready) {
            on_ready(AmsErrorHelper::success());
        }
    });
}

void AmsBackendSnapmaker::run_runout_refeed(int slot, ResumeReadyCallback on_ready) {
    // RESUME's own feed is gated on extruders_used, frozen during a print, so a plain RESUME
    // pauses again at once. AUTO_FEEDING has no such gate, homes, heats and flushes by itself,
    // returns early when loaded, and blocks until load_finish or raises (#991). Leave the runout
    // sensor on: FEED_AUTO needs it.
    if (!api_) {
        spdlog::warn("{} prepare_for_resume: IMoonrakerAPI unavailable", backend_log_tag());
        if (on_ready) {
            on_ready(AmsErrorHelper::not_connected("IMoonrakerAPI unavailable"));
        }
        return;
    }
    {
        // One refeed at a time: a second Resume tap while one runs would send a
        // second AUTO_FEEDING and leave the first caller unanswered.
        std::lock_guard<std::mutex> lock(mutex_);
        if (refeed_in_flight_) {
            spdlog::warn("{} prepare_for_resume: tool {} refeed already running", backend_log_tag(),
                         slot);
            if (on_ready) {
                on_ready(AmsErrorHelper::busy("refeed"));
            }
            return;
        }
        refeed_in_flight_ = true;
    }

    std::string chain = fmt::format("AUTO_FEEDING EXTRUDER={0} LOAD=1 PRINTING=1", slot);
    spdlog::info("{} prepare_for_resume: tool {} runout latched — driving AMS load "
                 "(AUTO_FEEDING) before RESUME",
                 backend_log_tag(), slot);

    // The refeed takes about 86 s under a spinner with no text.
    publish_notice({NoticeSeverity::INFO, lv_tr("Refeeding filament — this may take a minute"),
                    /*duration_ms=*/8000});

    auto tok = lifetime_.token();
    const char* tag = backend_log_tag();
    IMoonrakerAPI* api_ptr = api_;
    api_ptr->execute_gcode(
        chain,
        [this, tok, on_ready, tag, slot]() mutable {
            // IMoonrakerAPI callbacks fire on the libhv WebSocket thread; defer to
            // main so on_ready (and the backstop arm) run on the UI thread.
            tok.defer("AmsBackendSnapmaker::prepare_for_resume.ok",
                      [this, cb = std::move(on_ready), slot]() mutable {
                          await_refeed_outcome(slot, std::move(cb));
                      });
        },
        [this, tok, on_ready, tag, slot](const MoonrakerError& err) mutable {
            std::string msg = err.message;
            tok.defer("AmsBackendSnapmaker::prepare_for_resume.err", [this,
                                                                      cb = std::move(on_ready), tag,
                                                                      slot, msg]() {
                spdlog::error("{} prepare_for_resume: tool {} AMS load failed: {}", tag, slot, msg);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    mark_load_unconfirmed_locked(slot, msg);
                    refeed_in_flight_ = false;
                }
                // The text names the head: the firmware's spells it with a 0-based extruder name.
                if (cb) {
                    cb(unconfirmed_load_error(slot, "prepare_for_resume AMS load failed: " + msg));
                }
            });
        },
        // AUTO_FEEDING heats from cold + feeds + flushes; measured ~86s live, so
        // give generous headroom.
        /*timeout_ms=*/150000,
        /*silent=*/true);
}

void AmsBackendSnapmaker::mark_load_unconfirmed_locked(int head, std::string_view why) {
    if (head < 0 || head >= kNumTools) {
        return;
    }
    // A state no frame has named yet could be a print; only a known idle
    // printer has no Resume to hold.
    if (print_state_ && !print_in_progress_locked()) {
        return;
    }
    if (!load_unconfirmed_[head]) {
        spdlog::warn("{} tool {} load unconfirmed ({}); Resume waits for load_finish",
                     backend_log_tag(), head, why);
    }
    load_unconfirmed_[head] = true;
}

int AmsBackendSnapmaker::unconfirmed_load_head_locked(int preferred) const {
    if (preferred >= 0 && preferred < kNumTools && load_unconfirmed_[preferred]) {
        return preferred;
    }
    // Another head holds Resume only when the print is known to use it.
    for (int head = 0; head < kNumTools; ++head) {
        if (load_unconfirmed_[head] && static_cast<size_t>(head) < extruders_used_.size() &&
            extruders_used_[static_cast<size_t>(head)]) {
            return head;
        }
    }
    return -1;
}

void AmsBackendSnapmaker::await_refeed_outcome(int slot, ResumeReadyCallback on_ready) {
    bool wait = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wait = !feeder_reports_loaded(channel_snapshots_[slot]);
        if (wait) {
            // The status frame naming load_finish can trail the command's
            // answer; the head's next settled frame, or the timeout, decides.
            refeed_wait_ = RefeedWait{slot, std::move(on_ready)};
        }
    }
    if (!wait) {
        settle_refeed(slot, std::move(on_ready));
        return;
    }
    // The guard cancels the timer when the backend is destroyed.
    refeed_wait_timer_.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<AmsBackendSnapmaker*>(lv_timer_get_user_data(timer));
            self->finish_refeed_wait();
        },
        static_cast<uint32_t>(kRefeedFrameWait.count()), this));
    lv_timer_set_repeat_count(refeed_wait_timer_.get(), 1);
}

void AmsBackendSnapmaker::finish_refeed_wait() {
    std::optional<RefeedWait> wait;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wait.swap(refeed_wait_);
    }
    // Cancelling is safe from inside the timer's own callback.
    refeed_wait_timer_.reset();
    if (wait) {
        settle_refeed(wait->slot, std::move(wait->on_ready));
    }
}

void AmsBackendSnapmaker::settle_refeed(int slot, ResumeReadyCallback on_ready) {
    bool confirmed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        confirmed = feeder_reports_loaded(channel_snapshots_[slot]);
        refeed_in_flight_ = false;
        if (confirmed) {
            load_unconfirmed_[slot] = false;
        } else {
            mark_load_unconfirmed_locked(slot, "no load_finish after OK");
        }
    }
    if (!confirmed) {
        spdlog::error("{} prepare_for_resume: tool {} AUTO_FEEDING answered OK but the feeder "
                      "never reported load_finish",
                      backend_log_tag(), slot);
        if (on_ready) {
            on_ready(unconfirmed_load_error(slot, "prepare_for_resume AMS load unconfirmed"));
        }
        return;
    }
    spdlog::info("{} prepare_for_resume: tool {} AMS load complete (load_finish)",
                 backend_log_tag(), slot);
    if (on_ready) {
        on_ready(AmsErrorHelper::success());
    }
}

AmsError AmsBackendSnapmaker::unconfirmed_load_error(int head, std::string technical,
                                                     bool retry_on_resume) const {
    const std::string tool = helix::ui::tool_label_in_form(
        tool_noun(), display_tool_number_style(),
        // HEAD_LABEL_OK: Snapmaker's tools are its heads, so the tool number names the head
        helix::ui::tool_label(head), head, helix::ui::ToolLabelForm::Full);
    return AmsError(
        AmsResult::COMMAND_FAILED, std::move(technical),
        fmt::format(fmt::runtime(lv_tr("{} didn't load. Check that its hotend is seated and do a "
                                       "test extrude before resuming.")),
                    tool),
        retry_on_resume
            ? fmt::format(fmt::runtime(lv_tr("Tap Resume to try the load again from {}.")),
                          AmsErrorHelper::position_label(helix::lane_noun_for(*this, head), head))
            : std::string(lv_tr("Load it in the filament panel, then tap Resume.")));
}

bool AmsBackendSnapmaker::print_in_progress_locked() const {
    return print_state_ && (*print_state_ == "printing" || *print_state_ == "paused");
}

void AmsBackendSnapmaker::apply_print_state_locked(const std::string& state) {
    const bool had_state = print_state_.has_value();
    const bool was_in_progress = print_in_progress_locked();
    print_state_ = state;
    const bool in_progress = print_in_progress_locked();
    // A load's outcome and the used-heads check belong to one print. A reconnect mid-print keeps
    // them; one that finds no print forgets them.
    if ((had_state && was_in_progress != in_progress) || (!had_state && !in_progress)) {
        load_unconfirmed_.fill(false);
        used_heads_checked_ = false;
        awaiting_restart_file_ = false;
        ++print_generation_;
    }
}

void AmsBackendSnapmaker::note_print_start_from_here() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (print_in_progress_locked()) {
        load_unconfirmed_.fill(false);
        used_heads_checked_ = false;
        awaiting_restart_file_ = true;
        ++print_generation_;
    }
}

bool AmsBackendSnapmaker::used_heads_check_due_locked(bool frame_names_state,
                                                      bool frame_names_file) {
    // After a restart that never left the print, frames of the canceled print can still read
    // printing, so only the new file's name arms the check.
    const bool names_this_print =
        awaiting_restart_file_ ? frame_names_file : (frame_names_state || frame_names_file);
    if (used_heads_checked_ || !names_this_print || !print_state_ || *print_state_ != "printing") {
        return false;
    }
    awaiting_restart_file_ = false;
    used_heads_checked_ = true;
    return true;
}

std::set<int> AmsBackendSnapmaker::heads_for_tools_locked(const std::set<int>& tools) const {
    const std::vector<int> task_map = task_routing(extruders_used_, extruder_map_table_);
    const helix::FirmwareRouting routing = default_routing();
    std::set<int> heads;
    for (int tool : tools) {
        int head = routing.head(tool);
        if (tool >= 0 && static_cast<size_t>(tool) < task_map.size()) {
            head = task_map[static_cast<size_t>(tool)];
        }
        if (head >= 0 && head < kNumTools) {
            heads.insert(head);
        }
    }
    return heads;
}

void AmsBackendSnapmaker::warn_unloaded_used_heads(const std::string& filename, uint32_t print) {
    auto on_tools = [this, filename, print](std::set<int> tools) {
        if (tools.empty()) {
            spdlog::debug("{} '{}': tools not readable; no used-head check", backend_log_tag(),
                          filename);
            return;
        }
        std::vector<int> unloaded;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (print != print_generation_) {
                return;
            }
            for (int head : heads_for_tools_locked(tools)) {
                const ChannelSnapshot& snap = channel_snapshots_[static_cast<size_t>(head)];
                // The firmware feeds a head the task names before it is used.
                const bool firmware_loads = static_cast<size_t>(head) < extruders_used_.size() &&
                                            extruders_used_[static_cast<size_t>(head)];
                if (!feeder_serves_head(snap) || firmware_loads || feeder_reports_loaded(snap) ||
                    fed_past_feeder_locked(head) ||
                    helix::snapmaker::channel_state_in_progress(snap.state)) {
                    continue;
                }
                unloaded.push_back(head);
            }
        }
        for (int head : unloaded) {
            const std::string tool = helix::ui::tool_label_in_form(
                // HEAD_LABEL_OK: Snapmaker's tools are its heads, so the tool number names the head
                tool_noun(), display_tool_number_style(), helix::ui::tool_label(head), head,
                helix::ui::ToolLabelForm::Full);
            spdlog::warn("{} '{}' uses tool {}, whose feeder reports it not loaded",
                         backend_log_tag(), filename, head);
            publish_notification(
                NoticeSeverity::WARNING,
                fmt::format(fmt::runtime(lv_tr("{} isn't loaded. The print will pause when it "
                                               "needs it.")),
                            tool));
        }
    };
    if (file_tools_probe_) {
        file_tools_probe_(filename, std::move(on_tools));
        return;
    }
    if (!api_ || filename.empty()) {
        return;
    }
    if (!file_facts_) {
        file_facts_ = std::make_unique<FileStartFactsLoader>(api_);
    }
    // The footer at most: the check must not cost a download of the file.
    // The loader is owned here and drops its answer when destroyed.
    file_facts_->load(
        filename,
        [on_tools = std::move(on_tools)](FileStartFacts facts) {
            on_tools(file_tools_used(facts));
        },
        nullptr, nullptr, FileRead::Footer);
}

// Running filament records, persisted per printer

namespace {

constexpr const char* kRunningRecordsKey = "snapmaker/running_records";

nlohmann::json record_to_json(const helix::runout_other_head::FilamentRecord& r) {
    helix::json_util::ObjectBuilder record;
    record.add("vendor", r.vendor)
        .add("type", r.type)
        .add("subtype", r.subtype)
        .add_strings("colors", r.colors)
        .add("alpha", r.alpha)
        .add("multi_mode", r.multi_mode);
    return record.build();
}

std::optional<helix::runout_other_head::FilamentRecord> record_from_json(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    helix::runout_other_head::FilamentRecord r;
    r.vendor = helix::json_util::safe_string(j, "vendor", "");
    r.type = helix::json_util::safe_string(j, "type", "");
    r.subtype = helix::json_util::safe_string(j, "subtype", "");
    r.alpha = helix::json_util::safe_int(j, "alpha", 0xFF);
    r.multi_mode = helix::json_util::safe_int(j, "multi_mode", 0);
    if (const nlohmann::json* colors = helix::json_util::find_member(j, "colors");
        colors && colors->is_array()) {
        for (const auto& c : *colors) {
            if (c.is_string()) {
                r.colors.push_back(c.get<std::string>());
            }
        }
    }
    if (r.vendor.empty() || r.type.empty()) {
        return std::nullopt;
    }
    return r;
}

} // namespace

std::optional<AmsBackendSnapmaker::PersistedRunningRecords>
AmsBackendSnapmaker::read_persisted_running_records() {
    const helix::Config* config = helix::Config::get_instance();
    if (!config) {
        return std::nullopt;
    }
    const nlohmann::json* j = config->try_get_json(config->df() + kRunningRecordsKey);
    if (!j || !j->is_object()) {
        return std::nullopt;
    }
    PersistedRunningRecords saved;
    saved.file = helix::json_util::safe_string(*j, "file", "");
    saved.total_duration = helix::json_util::safe_double(*j, "total_duration", 0.0);
    if (saved.file.empty()) {
        return std::nullopt;
    }
    if (const nlohmann::json* heads = helix::json_util::find_member(*j, "heads");
        heads && heads->is_array()) {
        for (size_t i = 0; i < heads->size() && i < saved.records.size(); ++i) {
            saved.records[i] = record_from_json((*heads)[i]);
        }
    }
    return saved;
}

void AmsBackendSnapmaker::store_persisted_running_records(
    const std::optional<PersistedRunningRecords>& saved) {
    helix::Config* config = helix::Config::get_instance();
    if (!config) {
        return;
    }
    const std::string key = config->df() + kRunningRecordsKey;
    if (!saved) {
        if (!config->exists(key)) {
            return;
        }
        config->set<nlohmann::json>(key, nullptr);
    } else {
        nlohmann::json heads = nlohmann::json::array();
        for (const auto& r : saved->records) {
            heads.push_back(r ? record_to_json(*r) : nlohmann::json(nullptr));
        }
        helix::json_util::ObjectBuilder doc;
        doc.add("file", saved->file)
            .add("total_duration", saved->total_duration)
            .add("heads", std::move(heads));
        config->set<nlohmann::json>(key, doc.build());
    }
    config->save();
}

std::optional<helix::runout_other_head::FilamentRecord>
AmsBackendSnapmaker::task_record_locked(int head) const {
    // The record Auto-Replenish compares: vendor, type, subtype and color
    // record. A head whose vendor or type reads NONE is never a candidate.
    const auto idx = static_cast<size_t>(head);
    const auto& multi = task_color_multi_[idx];
    if (!task_vendor_[idx] || is_unset_task_field(*task_vendor_[idx]) || !task_type_[idx] ||
        is_unset_task_field(*task_type_[idx]) || !multi) {
        return std::nullopt;
    }
    return helix::runout_other_head::FilamentRecord{.vendor = *task_vendor_[idx],
                                                    .type = *task_type_[idx],
                                                    .subtype =
                                                        task_subtype_[idx].value_or(std::string{}),
                                                    .colors = multi->colors,
                                                    .alpha = multi->alpha,
                                                    .multi_mode = multi->mode};
}

void AmsBackendSnapmaker::note_pause_records_locked(FrameEffects& fx) {
    if (!persisted_records_read_) {
        persisted_records_read_ = true;
        persisted_records_ = read_persisted_running_records();
    }
    if (!print_in_progress_locked()) {
        running_records_.fill(std::nullopt);
        pause_records_.fill(std::nullopt);
        // Only a reported state ends the print: a frame before the first
        // print_stats says nothing about it.
        if (print_state_ && persisted_records_) {
            persisted_records_.reset();
            fx.persist_running_records = true;
        }
        return;
    }
    const bool paused = *print_state_ == "paused";
    if (paused && persisted_records_ &&
        std::none_of(running_records_.begin(), running_records_.end(),
                     [](const auto& r) { return r.has_value(); })) {
        // A process that starts into the pause never saw the print run. What an
        // earlier one saw stands in, if it saw this print.
        const auto& saved = *persisted_records_;
        if (!print_filename_.empty() && saved.file == print_filename_ && print_total_duration_ &&
            *print_total_duration_ >= saved.total_duration) {
            running_records_ = saved.records;
            spdlog::info("{} Recovered the running filament records of '{}' from before a restart",
                         backend_log_tag(), saved.file);
        }
    }
    bool running_changed = false;
    for (int i = 0; i < kNumTools; ++i) {
        const auto idx = static_cast<size_t>(i);
        if (!paused) {
            pause_records_[idx].reset();
            if (auto record = task_record_locked(i)) {
                if (!(running_records_[idx] == record)) {
                    running_changed = true;
                }
                running_records_[idx] = std::move(record);
            }
            continue;
        }
        auto& kept = pause_records_[idx];
        if (!kept) {
            kept = running_records_[idx] ? running_records_[idx] : task_record_locked(i);
        }
    }
    if (running_changed && !print_filename_.empty()) {
        persisted_records_ = PersistedRunningRecords{
            .file = print_filename_,
            .total_duration = print_total_duration_.value_or(0.0),
            .records = running_records_,
        };
        fx.persist_running_records = true;
    }
}

void AmsBackendSnapmaker::write_persisted_running_records() {
    std::optional<PersistedRunningRecords> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = persisted_records_;
    }
    store_persisted_running_records(snapshot);
}

std::optional<helix::runout_other_head::RunoutFacts>
AmsBackendSnapmaker::runout_other_head_facts(int runout_head) const {
    namespace roh = helix::runout_other_head;
    if (runout_head < 0 || runout_head >= kNumTools) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    roh::RunoutFacts facts;
    facts.runout_head = runout_head;
    facts.paused = print_state_ && *print_state_ == "paused";
    facts.active_head = system_info_.current_tool;
    facts.auto_switch_enabled = print_preferences_.auto_replenish;
    const auto& kept = pause_records_[static_cast<size_t>(runout_head)];
    facts.original = kept ? kept : task_record_locked(runout_head);
    facts.routing = extruder_map_table_;
    // RESUME refuses while the action code is not IDLE, which covers the heat, purge and clean of
    // a resume or of the firmware's own Auto-Replenish, with the print still paused.
    facts.printer_busy = facts.paused && action_code_ && *action_code_ != kActionCodeIdle;
    for (int i = 0; i < kNumTools; ++i) {
        const auto& snap = channel_snapshots_[static_cast<size_t>(i)];
        const auto& ext = extruder_states_[static_cast<size_t>(i)];
        roh::HeadFacts h;
        h.head = i;
        h.nozzle_diameter = ext.nozzle_diameter;
        h.nozzle_flow = ext.nozzle_volume_type.value_or(std::string{});
        // As cmd_INNER_AUTO_REPLENISH_FILAMENT tests it: the feeder can supply the head now, or it
        // finished a load into it.
        h.feeder_can_supply = snap.module_exist && !snap.disable_auto && snap.filament_detected &&
                              snap.sensor_enabled;
        h.loaded_by_feeder = snap.state == "load_finish" || h.feeder_can_supply;
        h.load_failed = snap.state == "load_fail";
        h.record = task_record_locked(i);
        facts.heads.push_back(std::move(h));
    }
    return facts;
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
