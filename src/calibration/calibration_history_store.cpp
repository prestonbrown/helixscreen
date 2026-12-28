// SPDX-License-Identifier: GPL-3.0-or-later
#include "calibration_history_store.h"

#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "moonraker_db_item.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <utility>

namespace helix::calibration {

using json = nlohmann::json;

std::optional<std::tm> parse_iso_date(std::string_view text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    int parts[3] = {0, 0, 0};
    const size_t starts[3] = {0, 5, 8};
    const size_t lengths[3] = {4, 2, 2};
    for (int p = 0; p < 3; ++p) {
        for (size_t k = 0; k < lengths[p]; ++k) {
            const char c = text[starts[p] + k];
            if (c < '0' || c > '9') {
                return std::nullopt;
            }
            parts[p] = parts[p] * 10 + (c - '0');
        }
    }
    const int year = parts[0];
    const int month = parts[1];
    const int day = parts[2];
    static constexpr int kDaysInMonth[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12 || day < 1 || day > kDaysInMonth[month - 1]) {
        return std::nullopt;
    }
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (month == 2 && day == 29 && !leap) {
        return std::nullopt;
    }
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    return tm;
}

std::string iso_date(std::time_t t) {
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

namespace {

json entry_to_json(const HistoryEntry& e) {
    return {{"date", e.date}, {"summary", e.summary}, {"values", e.values}};
}

json resume_point_to_json(const ResumePoint& point) {
    return {{"routine", point.routine},
            {"variant", point.variant},
            {"action", point.action},
            {"requested_at", point.requested_at}};
}

} // namespace

json history_to_json(const History& h, const std::optional<ResumePoint>& resume) {
    json steps = json::object();
    for (const auto& [id, e] : h) {
        steps[id] = entry_to_json(e);
    }
    json doc = {{"version", kHistorySchemaVersion}, {"steps", steps}};
    if (resume) {
        doc["resume"] = resume_point_to_json(*resume);
    }
    return doc;
}

std::optional<ResumePoint> resume_from_json(const json& j) {
    const json* r = j.is_object() ? json_util::find_member(j, "resume") : nullptr;
    if (!r || !r->is_object()) {
        return std::nullopt;
    }
    const json* routine = json_util::find_member(*r, "routine");
    const auto variant = json_util::read_integer_field(*r, "variant");
    const auto action = json_util::read_integer_field(*r, "action");
    if (!routine || !routine->is_string() || routine->get<std::string>().empty() || !variant ||
        !action || *variant < 0 || *action < 0) {
        spdlog::warn("[CalibrationHistory] Dropping a malformed resume point");
        return std::nullopt;
    }
    const json* requested = json_util::find_member(*r, "requested_at");
    const int64_t requested_at =
        requested && requested->is_number_integer() ? requested->get<int64_t>() : 0;
    return ResumePoint{routine->get<std::string>(), static_cast<int>(*variant),
                       static_cast<int>(*action), requested_at};
}

std::optional<History> history_from_json(const json& j) {
    if (!j.is_object() || json_util::read_integer_field(j, "version") != kHistorySchemaVersion) {
        return std::nullopt;
    }
    const json* steps = json_util::find_member(j, "steps");
    if (!steps || !steps->is_object()) {
        return std::nullopt;
    }
    History out;
    for (const auto& [id, e] : steps->items()) {
        if (!e.is_object()) {
            continue;
        }
        const json* date = json_util::find_member(e, "date");
        const json* summary = json_util::find_member(e, "summary");
        const json* values = json_util::find_member(e, "values");
        if (!date || !date->is_string() || !parse_iso_date(date->get<std::string>()) || !summary ||
            !summary->is_string() || !values || !values->is_object()) {
            spdlog::warn("[CalibrationHistory] Dropping a malformed '{}' entry", id);
            continue;
        }
        out[id] = HistoryEntry{date->get<std::string>(), summary->get<std::string>(), *values};
    }
    return out;
}

CalibrationHistory& CalibrationHistory::instance() {
    static CalibrationHistory history;
    return history;
}

void CalibrationHistory::load(IMoonrakerAPI& api, const std::string& printer_id) {
    if (printer_id_ && *printer_id_ != printer_id) {
        clear();
    }
    printer_id_ = printer_id;
    const uint64_t gen = ++generation_;
    IMoonrakerAPI* apip = &api;
    const LifetimeToken alive = api.lifetime_token();
    api.database_get_item(
        kHistoryDbNamespace, kHistoryDbKey,
        lifetime_.bg_cb("CalibrationHistory::load",
                        [this, gen, apip, alive](const json& value) {
                            if (gen != generation_ || alive.expired()) {
                                return;
                            }
                            auto loaded = history_from_json(value);
                            if (!loaded) {
                                spdlog::warn("[CalibrationHistory] The stored history is not one "
                                             "this version reads; leaving it as it is");
                                return;
                            }
                            merge_loaded(*apip, std::move(*loaded), resume_from_json(value));
                        }),
        lifetime_.bg_cb("CalibrationHistory::load_none",
                        [this, gen, apip, alive](const MoonrakerError& err) {
                            if (gen != generation_ || alive.expired()) {
                                return;
                            }
                            if (!err.is_not_found()) {
                                spdlog::warn("[CalibrationHistory] Could not read the history, "
                                             "holding new results until it loads: {}",
                                             err.message);
                                return;
                            }
                            spdlog::debug("[CalibrationHistory] No saved history yet");
                            merge_loaded(*apip, History{}, std::nullopt);
                        }));
}

void CalibrationHistory::merge_loaded(IMoonrakerAPI& api, History loaded,
                                      std::optional<ResumePoint> resume) {
    loaded_ = true;
    history_ = std::move(loaded);
    for (const auto& [id, e] : pending_) {
        history_[id] = e;
    }
    if (!resume_pending_) {
        resume_ = std::move(resume);
    }
    spdlog::debug("[CalibrationHistory] Loaded {} step result(s)", history_.size());
    bump();
    save(api);
}

void CalibrationHistory::record(IMoonrakerAPI& api, const std::string& step_id,
                                const std::string& summary, const json& values) {
    HistoryEntry e{iso_date(std::time(nullptr)), summary,
                   values.is_object() ? values : json::object()};
    history_[step_id] = e;
    recorded_this_session_.insert(step_id);
    last_recorded_ = step_id;
    bump();
    pending_[step_id] = std::move(e);
    if (loaded_) {
        save(api);
    }
}

void CalibrationHistory::set_resume(IMoonrakerAPI& api, std::optional<ResumePoint> point) {
    resume_ = std::move(point);
    bump();
    resume_pending_ = true;
    if (loaded_) {
        save(api);
    }
}

void CalibrationHistory::save(IMoonrakerAPI& api) {
    if (pending_.empty() && !resume_pending_) {
        return;
    }
    IMoonrakerAPI* apip = &api;
    read_item_for_update(
        api, kHistoryDbNamespace, kHistoryDbKey,
        lifetime_.bg_cb(
            "CalibrationHistory::save",
            [this, epoch = epoch_, apip, alive = api.lifetime_token()](const json& stored) {
                if (epoch == epoch_ && !alive.expired()) {
                    write_pending(*apip, stored);
                }
            }),
        [](const MoonrakerError& err) {
            spdlog::warn("[CalibrationHistory] Not saved yet, the history is unreadable: {}",
                         err.message);
        });
}

void CalibrationHistory::write_pending(IMoonrakerAPI& api, const json& stored) {
    if (pending_.empty() && !resume_pending_) {
        return; // an earlier save wrote them
    }
    if (!stored.is_null() && !history_from_json(stored)) {
        spdlog::warn("[CalibrationHistory] The stored history is not one this version reads; "
                     "leaving it as it is");
        return;
    }
    // A step or the resume point stays pending until its write is answered, so a reload or a
    // failure in between has it written again.
    const auto written = [this](History steps, bool resume, std::optional<ResumePoint> point) {
        return lifetime_.bg_cb(
            "CalibrationHistory::saved",
            [this, steps = std::move(steps), resume, point = std::move(point), epoch = epoch_]() {
                if (epoch != epoch_) {
                    return;
                }
                for (const auto& [id, e] : steps) {
                    const auto it = pending_.find(id);
                    if (it != pending_.end() && entry_to_json(it->second) == entry_to_json(e)) {
                        pending_.erase(it);
                    }
                }
                if (resume && resume_ == point) {
                    resume_pending_ = false;
                }
            });
    };
    const auto failed = [](const MoonrakerError& err) {
        spdlog::warn("[CalibrationHistory] Could not save: {}", err.message);
    };
    if (stored.is_null()) {
        api.database_post_item(kHistoryDbNamespace, kHistoryDbKey,
                               history_to_json(history_, resume_),
                               written(pending_, resume_pending_, resume_), failed);
        return;
    }
    // A dotted key sets one field of the record and leaves what other screens wrote.
    const std::string key = kHistoryDbKey;
    const History writing = pending_;
    for (const auto& [id, e] : writing) {
        api.database_post_item(kHistoryDbNamespace, key + ".steps." + id, entry_to_json(e),
                               written({{id, e}}, false, std::nullopt), failed);
    }
    if (!resume_pending_) {
        return;
    }
    if (resume_) {
        api.database_post_item(kHistoryDbNamespace, key + ".resume", resume_point_to_json(*resume_),
                               written({}, true, resume_), failed);
    } else if (json_util::find_member(stored, "resume")) {
        api.database_delete_item(kHistoryDbNamespace, key + ".resume",
                                 written({}, true, std::nullopt), failed);
    } else {
        resume_pending_ = false;
    }
}

void CalibrationHistory::clear() {
    ++generation_;
    ++epoch_;
    loaded_ = false;
    history_.clear();
    pending_.clear();
    recorded_this_session_.clear();
    resume_.reset();
    resume_pending_ = false;
    bump();
}

lv_subject_t* CalibrationHistory::version_subject() {
    if (!version_.is_live()) {
        if (!lv_is_initialized()) {
            return nullptr;
        }
        version_.init_int(0);
        subjects_.register_subject(&version_);
    }
    return &version_;
}

void CalibrationHistory::bump() {
    if (version_.is_live()) {
        lv_subject_set_int(&version_, lv_subject_get_int(&version_) + 1);
    }
}

const HistoryEntry* CalibrationHistory::entry(const std::string& step_id) const {
    const auto it = history_.find(step_id);
    return it == history_.end() ? nullptr : &it->second;
}

} // namespace helix::calibration
