// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_peek.h"

#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"

#include <spdlog/spdlog.h>

#include <ctime>

#include "hv/json.hpp"

namespace helix {

using dashboard::Reach;

namespace {

/// The objects and fields a tile shows. null asks for every field.
nlohmann::json watched_objects() {
    return nlohmann::json{
        {"webhooks", {"state", "state_message"}},
        {"print_stats", {"state", "filename", "print_duration", "info"}},
        {"display_status", {"progress"}},
        {"virtual_sdcard", {"progress"}},
        {"extruder", {"temperature", "target"}},
        {"heater_bed", {"temperature", "target"}},
    };
}

} // namespace

PrinterPeek::PrinterPeek(PeerTarget target, std::unique_ptr<IMoonrakerClient> client,
                         ChangedCallback on_changed)
    : target_(std::move(target)), client_(std::move(client)), on_changed_(std::move(on_changed)) {
    if (!client_) {
        status_.reach = Reach::Offline;
        return;
    }
    // Frames arrive on the client's thread; the token drops them once this peek is gone.
    notify_id_ = client_->register_notify_update([tok = lifetime_.token(),
                                                  this](const nlohmann::json& notification) {
        // File-list notices share this channel; only status frames carry printer objects.
        if (json_util::safe_string(notification, "method", "") != "notify_status_update") {
            return;
        }
        const auto* params = json_util::find_array(notification, "params");
        if (!params || params->empty() || !(*params)[0].is_object()) {
            return;
        }
        tok.defer("PrinterPeek::frame", [this, objects = (*params)[0]]() { apply_frame(objects); });
    });
}

PrinterPeek::~PrinterPeek() {
    lifetime_.invalidate();
    if (client_) {
        if (notify_id_ != 0) {
            client_->unsubscribe_notify_update(notify_id_);
        }
        client_->disconnect();
    }
}

void PrinterPeek::start(uint32_t now_ms) {
    if (!client_ || started_) {
        return;
    }
    started_ = true;
    started_ms_ = now_ms;
    now_ms_ = now_ms;
    spdlog::info("[PrinterPeek] Watching '{}' at {}", target_.printer_id, target_.ws_url);
    const int rc = client_->connect(
        target_.ws_url.c_str(),
        [tok = lifetime_.token(), this]() {
            tok.defer("PrinterPeek::connected", [this]() { on_connected(); });
        },
        [tok = lifetime_.token(), this]() {
            tok.defer("PrinterPeek::disconnected", [this]() { on_disconnected(); });
        });
    if (rc != 0) {
        spdlog::info("[PrinterPeek] '{}' could not start a connection ({})", target_.printer_id,
                     rc);
        set_reach(Reach::Offline);
    }
}

bool PrinterPeek::poll(uint32_t now_ms) {
    if (!client_ || !started_) {
        return false;
    }
    now_ms_ = now_ms;
    const Reach before = status_.reach;
    switch (client_->get_connection_state()) {
    case ConnectionState::CONNECTED:
        // on_connected() moves reach to Online once its subscription answers.
        if (status_.reach == Reach::Online && status_.klippy_state != "ready" &&
            now_ms - subscribed_ms_ >= kResubscribeMs) {
            subscribe();
        }
        break;
    case ConnectionState::CONNECTING:
        if (status_.reach == Reach::Connecting && now_ms - started_ms_ >= kConnectGraceMs) {
            set_reach(Reach::Offline);
        }
        break;
    case ConnectionState::RECONNECTING:
    case ConnectionState::DISCONNECTED:
    case ConnectionState::FAILED:
        if (status_.reach == Reach::Online ||
            (status_.reach == Reach::Connecting && now_ms - started_ms_ >= kConnectGraceMs)) {
            set_reach(Reach::Offline);
        }
        break;
    }
    return status_.reach != before;
}

void PrinterPeek::on_connected() {
    spdlog::debug("[PrinterPeek] '{}' connected", target_.printer_id);
    subscribe();
    fetch_webcams();
}

void PrinterPeek::on_disconnected() {
    // Klipper dropping while Moonraker still answers is a restart, not an offline printer:
    // the tile reads not ready, and poll() asks again until it is.
    if (client_ && client_->get_connection_state() == ConnectionState::CONNECTED) {
        spdlog::debug("[PrinterPeek] '{}' Klipper disconnected", target_.printer_id);
        status_.reach = Reach::Online;
        status_.klippy_state = "startup";
        subscribed_ms_ = now_ms_;
        notify_changed();
        return;
    }
    spdlog::debug("[PrinterPeek] '{}' disconnected", target_.printer_id);
    set_reach(Reach::Offline);
}

void PrinterPeek::subscribe() {
    subscribed_ms_ = now_ms_;
    client_->send_jsonrpc(
        "printer.objects.subscribe", json_util::objects_params(watched_objects()),
        [tok = lifetime_.token(), this](const nlohmann::json& response) {
            const auto* status = json_util::find_path(response, "result", "status");
            if (!status || !status->is_object()) {
                return;
            }
            tok.defer("PrinterPeek::subscribed", [this, objects = *status]() {
                set_reach(Reach::Online);
                apply_frame(objects);
            });
        },
        [tok = lifetime_.token(), this](const MoonrakerError& err) {
            spdlog::debug("[PrinterPeek] Subscribe failed: {}", err.message);
            // Klippy not ready answers an error; the connection is still up, and
            // poll() asks again until Klipper is ready.
            tok.defer("PrinterPeek::subscribe_failed", [this]() {
                set_reach(Reach::Online);
                status_.klippy_state = "startup";
                notify_changed();
            });
        },
        0, /*silent=*/true);
}

void PrinterPeek::fetch_webcams() {
    client_->send_jsonrpc(
        "server.webcams.list", nlohmann::json::object(),
        [tok = lifetime_.token(), this](const nlohmann::json& response) {
            std::vector<WebcamInfo> cams;
            if (const auto* list = json_util::find_path(response, "result", "webcams");
                list && list->is_array()) {
                for (const auto& entry : *list) {
                    WebcamInfo cam = webcam::parse_webcam_entry(entry);
                    if (!webcam::is_own_screen_webcam(cam)) {
                        cams.push_back(std::move(cam));
                    }
                }
            }
            tok.defer("PrinterPeek::webcams", [this, cams = std::move(cams)]() {
                std::optional<WebcamInfo> pick = webcam::auto_pick(cams);
                if (pick) {
                    webcam::resolve_webcam_url_against(target_.http_base, pick->stream_url);
                    webcam::resolve_webcam_url_against(target_.http_base, pick->snapshot_url);
                }
                camera_ = std::move(pick);
                notify_changed();
            });
        },
        [](const MoonrakerError&) {}, 0, /*silent=*/true);
}

void PrinterPeek::fetch_job_metadata() {
    if (status_.filename.empty()) {
        return;
    }
    if (metadata_requested_for_ == status_.filename &&
        (!metadata_failed_ || now_ms_ - metadata_failed_ms_ < kMetadataRetryMs)) {
        return;
    }
    metadata_requested_for_ = status_.filename;
    metadata_failed_ = false;
    client_->send_jsonrpc(
        "server.files.metadata", nlohmann::json{{"filename", status_.filename}},
        [tok = lifetime_.token(), this, file = status_.filename](const nlohmann::json& response) {
            const auto* result = json_util::find_object(response, "result");
            const int estimate =
                result ? static_cast<int>(json_util::safe_double(*result, "estimated_time", 0.0))
                       : 0;
            tok.defer("PrinterPeek::metadata", [this, file, estimate]() {
                status_.metadata_for = file;
                status_.slicer_estimate_s = estimate;
                recompute_time_left();
                notify_changed();
            });
        },
        [tok = lifetime_.token(), this, file = status_.filename](const MoonrakerError&) {
            // Asked again by a frame for the same job once kMetadataRetryMs has passed.
            tok.defer("PrinterPeek::metadata_failed", [this, file]() {
                if (metadata_requested_for_ == file) {
                    metadata_failed_ = true;
                    metadata_failed_ms_ = now_ms_;
                }
            });
        },
        0, /*silent=*/true);
}

void PrinterPeek::fetch_last_job_end() {
    client_->send_jsonrpc(
        "server.history.list", nlohmann::json{{"limit", 1}, {"order", "desc"}},
        [tok = lifetime_.token(), this](const nlohmann::json& response) {
            double end_time = 0.0;
            if (const auto* jobs = json_util::find_path(response, "result", "jobs");
                jobs && jobs->is_array() && !jobs->empty()) {
                end_time = json_util::safe_double((*jobs)[0], "end_time", 0.0);
            }
            tok.defer("PrinterPeek::history", [this, end_time]() {
                status_.job_end_time = end_time;
                notify_changed();
            });
        },
        [](const MoonrakerError&) {}, 0, /*silent=*/true);
}

void PrinterPeek::apply_frame(const nlohmann::json& objects) {
    const std::string file_before = status_.filename;
    const PrintJobState job_before = status_.job;
    const bool knew_job = status_.job_known;
    const bool changed = dashboard::apply_status(status_, objects);

    if (status_.filename != file_before || !printer_has_job(status_.job)) {
        eta_.reset();
    }
    if (printer_has_job(status_.job)) {
        fetch_job_metadata();
    }
    const bool just_ended = job_has_ended(status_.job) && (!knew_job || job_before != status_.job);
    if (just_ended) {
        if (knew_job && printer_has_job(job_before)) {
            // Seen ending: now is when it ended.
            status_.job_end_time = static_cast<double>(std::time(nullptr));
        } else if (client_) {
            fetch_last_job_end();
        }
    }
    recompute_time_left();
    if (changed) {
        notify_changed();
    }
}

void PrinterPeek::recompute_time_left() {
    // RAW_PRINT_STATE_OK: a watched printer has no PrinterState or lifecycle; its own
    // print_stats.state is the only print state there is.
    if (status_.job != PrintJobState::PRINTING && status_.job != PrintJobState::PAUSED) {
        time_left_s_ = PrintEtaEstimator::kNoEstimate;
        return;
    }
    const double progress = dashboard::job_progress(status_);
    PrintEtaInputs in;
    in.progress_fraction = progress;
    in.progress_pct = progress > 0.0 ? static_cast<int>(progress * 100.0) : 0;
    in.file_fraction = status_.file_progress;
    in.print_duration_s = status_.print_duration_s;
    if (status_.metadata_for == status_.filename) {
        in.slicer_estimate_s = status_.slicer_estimate_s;
    }
    time_left_s_ = eta_.remaining_seconds(in);
}

void PrinterPeek::set_reach(Reach reach) {
    if (status_.reach == reach) {
        return;
    }
    status_.reach = reach;
    notify_changed();
}

void PrinterPeek::notify_changed() {
    if (on_changed_) {
        on_changed_();
    }
}

} // namespace helix
