// SPDX-License-Identifier: GPL-3.0-or-later
#include "calibration_history_store.h"

#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <cstdio>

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

json history_to_json(const History& h, const std::optional<ResumePoint>& resume,
                     const std::optional<ArmedRoutine>& armed) {
    json steps = json::object();
    for (const auto& [id, e] : h) {
        steps[id] = {{"date", e.date}, {"summary", e.summary}, {"values", e.values}};
    }
    json doc = {{"version", kHistorySchemaVersion}, {"steps", steps}};
    if (resume) {
        doc["resume"] = {
            {"routine", resume->routine}, {"variant", resume->variant}, {"action", resume->action}};
    }
    if (armed) {
        doc["armed"] = {{"routine", armed->routine},
                        {"variant", armed->variant},
                        {"armed_at", armed->armed_at},
                        {"klippy_eventtime", armed->klippy_eventtime}};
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
    return ResumePoint{routine->get<std::string>(), static_cast<int>(*variant),
                       static_cast<int>(*action)};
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

std::optional<ArmedRoutine> armed_from_json(const json& j) {
    const json* a = j.is_object() ? json_util::find_member(j, "armed") : nullptr;
    if (!a || !a->is_object()) {
        return std::nullopt;
    }
    const json* routine = json_util::find_member(*a, "routine");
    const auto variant = json_util::read_integer_field(*a, "variant");
    const json* at = json_util::find_member(*a, "armed_at");
    const json* eventtime = json_util::find_member(*a, "klippy_eventtime");
    if (!routine || !routine->is_string() || routine->get<std::string>().empty() || !variant ||
        *variant < 0 || !at || !at->is_string() || !eventtime || !eventtime->is_number()) {
        spdlog::warn("[CalibrationHistory] Dropping a malformed armed routine");
        return std::nullopt;
    }
    return ArmedRoutine{routine->get<std::string>(), static_cast<int>(*variant),
                        at->get<std::string>(), eventtime->get<double>()};
}

CalibrationHistory& CalibrationHistory::instance() {
    static CalibrationHistory history;
    return history;
}

void CalibrationHistory::load(IMoonrakerAPI& api) {
    const uint64_t gen = ++generation_;
    IMoonrakerAPI* apip = &api;
    api.database_get_item(
        kHistoryDbNamespace, kHistoryDbKey,
        lifetime_.bg_cb("CalibrationHistory::load",
                        [this, gen, apip](const json& value) {
                            if (gen != generation_) {
                                return;
                            }
                            auto loaded = history_from_json(value);
                            if (!loaded) {
                                spdlog::warn("[CalibrationHistory] The stored history is not one "
                                             "this version reads; leaving it as it is");
                                return;
                            }
                            merge_loaded(*apip, std::move(*loaded), resume_from_json(value),
                                         armed_from_json(value));
                        }),
        lifetime_.bg_cb("CalibrationHistory::load_none",
                        [this, gen, apip](const MoonrakerError& err) {
                            if (gen != generation_) {
                                return;
                            }
                            if (!err.is_not_found()) {
                                spdlog::warn("[CalibrationHistory] Could not read the history, "
                                             "holding new results until it loads: {}",
                                             err.message);
                                return;
                            }
                            spdlog::debug("[CalibrationHistory] No saved history yet");
                            merge_loaded(*apip, History{}, std::nullopt, std::nullopt);
                        }));
}

void CalibrationHistory::merge_loaded(IMoonrakerAPI& api, History loaded,
                                      std::optional<ResumePoint> resume,
                                      std::optional<ArmedRoutine> armed) {
    loaded_ = true;
    history_ = std::move(loaded);
    const bool write_back = resume_pending_ || armed_pending_ || !pending_.empty();
    if (!resume_pending_) {
        resume_ = std::move(resume);
    }
    if (!armed_pending_) {
        armed_ = std::move(armed);
    }
    resume_pending_ = false;
    armed_pending_ = false;
    spdlog::debug("[CalibrationHistory] Loaded {} step result(s)", history_.size());
    bump();
    if (!write_back) {
        return;
    }
    for (auto& [id, e] : pending_) {
        history_[id] = std::move(e);
    }
    pending_.clear();
    save(api);
}

void CalibrationHistory::record(IMoonrakerAPI& api, const std::string& step_id,
                                const std::string& summary, const json& values) {
    HistoryEntry e{iso_date(std::time(nullptr)), summary,
                   values.is_object() ? values : json::object()};
    history_[step_id] = e;
    bump();
    if (!loaded_) {
        // Writing before a load succeeds would replace the stored history
        // with this one entry.
        pending_[step_id] = std::move(e);
        return;
    }
    save(api);
}

void CalibrationHistory::set_resume(IMoonrakerAPI& api, std::optional<ResumePoint> point) {
    resume_ = std::move(point);
    bump();
    if (!loaded_) {
        resume_pending_ = true;
        return;
    }
    save(api);
}

void CalibrationHistory::set_armed(IMoonrakerAPI& api, std::optional<ArmedRoutine> armed) {
    armed_ = std::move(armed);
    bump();
    if (!loaded_) {
        armed_pending_ = true;
        return;
    }
    save(api);
}

void CalibrationHistory::save(IMoonrakerAPI& api) {
    api.database_post_item(kHistoryDbNamespace, kHistoryDbKey,
                           history_to_json(history_, resume_, armed_), nullptr,
                           [](const MoonrakerError& err) {
                               spdlog::warn("[CalibrationHistory] Could not save: {}", err.message);
                           });
}

void CalibrationHistory::clear() {
    ++generation_;
    loaded_ = false;
    history_.clear();
    pending_.clear();
    resume_.reset();
    resume_pending_ = false;
    armed_.reset();
    armed_pending_ = false;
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
