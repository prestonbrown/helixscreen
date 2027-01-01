// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_history_api.h"

#include "core/text_io.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_api_internal.h"
#include "print_history_parse.h"
#include "print_photos.h"
#include "try_reserve.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>

#include "hv/json.hpp"

using namespace helix;

namespace {

/**
 * @brief Format filament usage in mm to human-readable string
 * @param mm Filament length in millimeters
 * @return Formatted string like "12.5m" or "1.2km"
 */
std::string format_history_filament(double mm) {
    char buf[32];
    if (mm < 1000) {
        snprintf(buf, sizeof(buf), "%.0fmm", mm);
    } else if (mm < 1000000) {
        snprintf(buf, sizeof(buf), "%.1fm", mm / 1000.0);
    } else {
        snprintf(buf, sizeof(buf), "%.2fkm", mm / 1000000.0);
    }
    return std::string(buf);
}

/**
 * @brief Drop the materials of slots the file plans no filament for
 *
 * OrcaSlicer names every profile of the project in filament_type. The slots pair with
 * @p weights by position; with no usable weight or a differing count the list stays.
 * Shares need no unit, so they hold for grams and for millimeters.
 */
void keep_used_filaments(PrintHistoryJob& job, const std::vector<double>& weights) {
    const std::vector<std::string> slots = text_io::split_trimmed(job.filament_type, ';');
    if (slots.size() != weights.size() ||
        std::none_of(weights.begin(), weights.end(), [](double w) { return w > 0.0; })) {
        return;
    }
    std::string used;
    std::vector<float> shares;
    std::string_view first;
    bool mixed = false;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (weights[i] <= 0.0 || slots[i].empty()) {
            continue;
        }
        if (used.empty()) {
            first = slots[i];
        } else {
            used += ';';
        }
        used += slots[i];
        mixed = mixed || slots[i] != first;
        shares.push_back(static_cast<float>(weights[i]));
    }
    job.filament_type = std::move(used);
    // A history holds thousands of jobs: only one that splits between materials keeps weights.
    if (mixed) {
        job.filament_shares = std::move(shares);
    }
}

} // anonymous namespace

PrintHistoryJob helix::parse_history_job(const nlohmann::json& job_json) {
    PrintHistoryJob job;

    // String fields. json::value() is safe for a MISSING key but NOT for a key
    // present with a null value — it calls get<std::string>() on the null and
    // throws type_error.302. Moonraker writes a null "filename" for jobs whose
    // source file has since been deleted, and there is no try/catch on this
    // path: one such row would abort the whole server.history.list parse, so
    // on_success never fires and the history panel spins forever.
    job.job_id = helix::json_util::safe_string(job_json, "job_id", "");
    job.filename = helix::json_util::safe_string(job_json, "filename", "");
    job.status = parse_job_status(helix::json_util::safe_string(job_json, "status", "unknown"));

    // end_time is null for in-progress jobs. The safe_* readers also coerce the
    // JSON strings some Moonraker forks write (prestonbrown/helixscreen#1713).
    job.start_time = helix::json_util::safe_double(job_json, "start_time");
    job.end_time = helix::json_util::safe_double(job_json, "end_time");
    job.print_duration = helix::json_util::safe_double(job_json, "print_duration");
    job.total_duration = helix::json_util::safe_double(job_json, "total_duration");
    job.filament_used = helix::json_util::safe_double(job_json, "filament_used");

    // Boolean. value() throws on a present-but-null "exists" just as it does above.
    job.exists = helix::json_util::safe_bool(job_json, "exists", false);

    // Metadata (may be nested or null)
    if (const json* meta_json = helix::json_util::find_object(job_json, "metadata")) {
        const json& meta = *meta_json;
        job.filament_type = moonraker_internal::json_string_list_or(meta, "filament_type");
        keep_used_filaments(job, moonraker_internal::parse_filament_weights(meta));
        job.layer_count = moonraker_internal::json_count_or_zero(meta, "layer_count");
        job.slicer_estimate = helix::json_util::safe_double(meta, "estimated_time");
        job.layer_height = helix::json_util::safe_double(meta, "layer_height");
        job.object_height = helix::json_util::safe_double(meta, "object_height");
        job.nozzle_temp = helix::json_util::safe_double(meta, "first_layer_extr_temp");
        job.bed_temp = helix::json_util::safe_double(meta, "first_layer_bed_temp");

        job.thumbnails = helix::parse_thumbnails(meta);

        // UUID and file size for precise history matching
        job.uuid = helix::json_util::safe_string(meta, "uuid", "");
        job.size_bytes = helix::json_util::safe_size_t(meta, "size");

        // Source gcode mtime. Same field server.files.metadata returns, carried
        // in the history snapshot; it is what tells a thumbnail consumer that a
        // re-slice under the same filename outdated the cached render. Absent
        // means 0, which every consumer reads as "skip freshness validation".
        job.modified = helix::json_util::safe_double(meta, "modified");
    }

    if (const nlohmann::json* aux = helix::json_util::find_member(job_json, "auxiliary_data")) {
        job.photos = helix::parse_photo_aux(*aux);
    }

    // This runs on the WebSocket thread: format nothing that reads settings,
    // subjects or the UI language here.
    job.filament_str = format_history_filament(job.filament_used);

    return job;
}

// MoonrakerHistoryAPI Implementation

MoonrakerHistoryAPI::MoonrakerHistoryAPI(IMoonrakerClient& client) : client_(client) {}

void MoonrakerHistoryAPI::get_history_list(int limit, int start, double since, double before,
                                           HistoryListCallback on_success, ErrorCallback on_error) {
    helix::json_util::ObjectBuilder params_builder;
    params_builder.add("limit", limit).add("start", start);

    // Only add time filters if non-zero
    if (since > 0) {
        params_builder.add("since", since);
    }
    if (before > 0) {
        params_builder.add("before", before);
    }
    const json params = params_builder.build();

    spdlog::debug("[HistoryAPI] get_history_list(limit={}, start={}, since={}, before={})", limit,
                  start, since, before);

    client_.send_jsonrpc(
        "server.history.list", params,
        [on_success, on_error](const json& response) {
            std::vector<PrintHistoryJob> jobs;
            uint64_t total_count = 0;

            if (const json* reply = helix::json_util::find_member(response, "result")) {
                const json& result = *reply;
                // Use null-safe access - count might be null in edge cases
                total_count =
                    helix::json_util::read_field<uint64_t>(result, "count").value_or(total_count);

                if (const json* jobs_json = helix::json_util::find_array(result, "jobs")) {
                    // A page's length is the server's to decide; on the firmware
                    // a vector that cannot grow aborts the board. This covers the
                    // page's buffer; each job's strings still allocate as parsed.
                    if (!helix::try_reserve(jobs, jobs_json->size())) {
                        moonraker_internal::report_error(on_error, MoonrakerErrorType::UNKNOWN,
                                                         "get_history_list",
                                                         "not enough memory for the history page");
                        return;
                    }
                    helix::json_util::for_each_element(*jobs_json, [&jobs](const json& job_json) {
                        jobs.push_back(parse_history_job(job_json));
                    });
                }
            }

            spdlog::debug("[HistoryAPI] get_history_list returned {} jobs (total: {})", jobs.size(),
                          total_count);

            if (on_success) {
                on_success(jobs, total_count);
            }
        },
        on_error);
}

void MoonrakerHistoryAPI::get_history_totals(HistoryTotalsCallback on_success,
                                             ErrorCallback on_error) {
    spdlog::debug("[HistoryAPI] get_history_totals()");

    client_.send_jsonrpc(
        "server.history.totals", helix::json_util::ObjectBuilder().build(),
        [on_success](const json& response) {
            PrintHistoryTotals totals;

            const json* job_totals = helix::json_util::find_path(response, "result", "job_totals");
            if (job_totals && job_totals->is_object()) {
                const json& jt = *job_totals;
                // Null-safe numeric access for all fields
                totals.total_jobs = helix::json_util::read_field<uint64_t>(jt, "total_jobs")
                                        .value_or(totals.total_jobs);
                if (auto total_time = helix::json_util::read_field<double>(jt, "total_time")) {
                    totals.total_time = static_cast<uint64_t>(*total_time);
                }
                totals.total_filament_used =
                    helix::json_util::read_field<double>(jt, "total_filament_used")
                        .value_or(totals.total_filament_used);
                totals.longest_job = helix::json_util::read_field<double>(jt, "longest_job")
                                         .value_or(totals.longest_job);
                // Note: Moonraker doesn't provide breakdown counts (completed/cancelled/failed)
                // These must be calculated client-side from the job list if needed
            }

            spdlog::debug("[HistoryAPI] get_history_totals: {} jobs, {}s total time",
                          totals.total_jobs, totals.total_time);

            if (on_success) {
                on_success(totals);
            }
        },
        on_error);
}

void MoonrakerHistoryAPI::delete_history_job(const std::string& job_id, SuccessCallback on_success,
                                             ErrorCallback on_error) {
    const json params = helix::json_util::ObjectBuilder().add("uid", job_id).build();

    spdlog::debug("[HistoryAPI] delete_history_job(uid={})", job_id);

    client_.send_jsonrpc(
        "server.history.delete_job", params,
        [on_success, job_id](const json& /*response*/) {
            spdlog::info("[HistoryAPI] Deleted history job: {}", job_id);
            if (on_success) {
                on_success();
            }
        },
        on_error);
}
