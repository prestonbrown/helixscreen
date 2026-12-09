// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/usage_history.h"

#include "core/file_io.h"
#include "json_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include "hv/json.hpp"

namespace helix::telemetry {

using nlohmann::json;

struct UsageHistory::Sections {
    json first_use = json::object();
    json last_run = json::object();
    /// {"attempts": n, "run": {...open run...}, "reports": [...]}
    json wizard = json::object();
};

UsageHistory::UsageHistory(std::string path)
    : path_(std::move(path)), sections_(new Sections, [](Sections* s) { delete s; }) {}

namespace {

// Howard Hinnant's civil-calendar conversions (proleptic Gregorian, UTC).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

const char* run_key(TrackedRun run) {
    switch (run) {
    case TrackedRun::Coach:
        return "coach";
    case TrackedRun::PaTower:
        return "pa_tower";
    case TrackedRun::Calibration:
        return "calibration";
    }
    return "coach";
}

/// The members of @p from whose value is a valid day string.
json day_map(const json* from) {
    json out = json::object();
    if (from == nullptr) {
        return out;
    }
    for (const auto& [k, v] : from->items()) {
        if (v.is_string() && parse_day(v.get_ref<const std::string&>())) {
            out[k] = v;
        }
    }
    return out;
}

} // namespace

int64_t utc_day(std::time_t t) {
    const auto secs = static_cast<int64_t>(t);
    return secs >= 0 ? secs / 86400 : (secs - 86399) / 86400;
}

std::string day_string(int64_t day) {
    int64_t y = 0;
    unsigned m = 0;
    unsigned d = 0;
    civil_from_days(day, y, m, d);
    return fmt::format("{:04}-{:02}-{:02}", y, m, d);
}

std::optional<int64_t> parse_day(std::string_view s) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') {
        return std::nullopt;
    }
    auto digits = [&](size_t at, size_t n, unsigned& out) {
        out = 0;
        for (size_t i = at; i < at + n; ++i) {
            if (s[i] < '0' || s[i] > '9') {
                return false;
            }
            out = out * 10 + static_cast<unsigned>(s[i] - '0');
        }
        return true;
    };
    unsigned y = 0;
    unsigned m = 0;
    unsigned d = 0;
    if (!digits(0, 4, y) || !digits(5, 2, m) || !digits(8, 2, d) || m < 1 || m > 12 || d < 1 ||
        d > 31) {
        return std::nullopt;
    }
    const int64_t day = days_from_civil(y, m, d);
    // 2024-02-31 would roll into March; it is not a date.
    if (day_string(day) != s) {
        return std::nullopt;
    }
    return day;
}

void UsageHistory::load() {
    first_seen_.reset();
    sections_->first_use = json::object();
    sections_->last_run = json::object();
    sections_->wizard = json::object();
    if (path_.empty()) {
        return;
    }
    const auto text = helix::text_io::read_file(path_, 64 * 1024);
    if (!text) {
        return;
    }
    const json data = json::parse(*text, nullptr, false);
    if (!data.is_object()) {
        spdlog::warn("[UsageHistory] Ignoring unreadable {}", path_);
        return;
    }
    first_seen_ = parse_day(helix::json_util::safe_string(data, "first_seen_day"));
    sections_->first_use = day_map(helix::json_util::find_object(data, "first_use_day"));
    sections_->last_run = day_map(helix::json_util::find_object(data, "last_run_day"));
    if (const auto* wizard = helix::json_util::find_object(data, "wizard")) {
        sections_->wizard = *wizard;
    }
}

bool UsageHistory::save() const {
    if (path_.empty()) {
        return false;
    }
    json data = json::object();
    if (first_seen_) {
        data["first_seen_day"] = day_string(*first_seen_);
    }
    data["first_use_day"] = sections_->first_use;
    data["last_run_day"] = sections_->last_run;
    if (!sections_->wizard.empty()) {
        data["wizard"] = sections_->wizard;
    }
    const bool ok = helix::text_io::write_file_atomic(path_, helix::json_util::safe_dump(data, 2));
    if (!ok) {
        spdlog::warn("[UsageHistory] Could not write {}", path_);
    }
    return ok;
}

void UsageHistory::erase() {
    first_seen_.reset();
    sections_->first_use = json::object();
    sections_->last_run = json::object();
    sections_->wizard = json::object();
    if (path_.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(path_, ec);
}

int64_t UsageHistory::first_seen_day(int64_t today) {
    if (!first_seen_) {
        first_seen_ = today;
    }
    return *first_seen_;
}

std::optional<int> UsageHistory::mark_first_use(std::string_view key, int64_t today) {
    const std::string k(key);
    if (sections_->first_use.contains(k)) {
        return std::nullopt;
    }
    const int64_t since = first_seen_day(today);
    sections_->first_use[k] = day_string(today);
    return static_cast<int>(std::max<int64_t>(0, today - since));
}

void UsageHistory::mark_run(TrackedRun run, int64_t today) {
    sections_->last_run[run_key(run)] = day_string(today);
}

namespace {

/// The report for a run that ended @p completed, @p run's elapsed time ago.
json wizard_report(const json& run, bool completed) {
    json report;
    report["furthest_step"] = helix::json_util::safe_string(run, "furthest");
    report["abandoned_step"] = completed ? "" : helix::json_util::safe_string(run, "step");
    report["completed"] = completed;
    report["duration_sec"] = std::max<int64_t>(0, helix::json_util::safe_int64(run, "elapsed"));
    report["attempt"] = helix::json_util::safe_int(run, "attempt", 1);
    return report;
}

/// Adds the time since @p run's last event to its elapsed time and moves the
/// event marks to @p at.
void advance_wizard_run(json& run, const UsageHistory::WizardTime& at) {
    int64_t step = 0;
    if (helix::json_util::safe_string(run, "process") == at.process) {
        step = at.mono_sec - helix::json_util::safe_int64(run, "mono");
    } else {
        step = std::min(at.wall_sec - helix::json_util::safe_int64(run, "last_change"),
                        UsageHistory::kWizardRestartBridgeSec);
    }
    run["elapsed"] = helix::json_util::safe_int64(run, "elapsed") + std::max<int64_t>(0, step);
    run["process"] = at.process;
    run["mono"] = at.mono_sec;
    run["last_change"] = at.wall_sec;
}

} // namespace

void UsageHistory::wizard_step(std::string_view step, int order, const WizardTime& at) {
    json* run = helix::json_util::find_object(sections_->wizard, "run");
    if (run == nullptr) {
        const int attempt = helix::json_util::safe_int(sections_->wizard, "attempts") + 1;
        sections_->wizard["attempts"] = attempt;
        sections_->wizard["run"] = {{"attempt", attempt},  {"furthest_order", -1},
                                    {"elapsed", 0},        {"process", at.process},
                                    {"mono", at.mono_sec}, {"last_change", at.wall_sec}};
        run = helix::json_util::find_object(sections_->wizard, "run");
    }
    advance_wizard_run(*run, at);
    (*run)["step"] = std::string(step);
    if (order > helix::json_util::safe_int(*run, "furthest_order", -1)) {
        (*run)["furthest_order"] = order;
        (*run)["furthest"] = std::string(step);
    }
}

std::vector<json> UsageHistory::wizard_finish(const WizardTime& at) {
    std::vector<json> reports = take_wizard_reports();
    if (json* run = helix::json_util::find_object(sections_->wizard, "run")) {
        advance_wizard_run(*run, at);
        reports.push_back(wizard_report(*run, true));
        sections_->wizard.erase("run");
    }
    return reports;
}

void UsageHistory::wizard_abandon_open() {
    const json* run = helix::json_util::find_object(sections_->wizard, "run");
    if (run == nullptr) {
        return;
    }
    json report = wizard_report(*run, false);
    if (!sections_->wizard["reports"].is_array()) {
        sections_->wizard["reports"] = json::array();
    }
    sections_->wizard["reports"].push_back(std::move(report));
    sections_->wizard.erase("run");
}

std::vector<json> UsageHistory::take_wizard_reports() {
    std::vector<json> out;
    if (const json* reports = helix::json_util::find_array(sections_->wizard, "reports")) {
        out.assign(reports->begin(), reports->end());
    }
    sections_->wizard.erase("reports");
    return out;
}

bool UsageHistory::has_wizard_state() const {
    return helix::json_util::find_object(sections_->wizard, "run") != nullptr ||
           helix::json_util::find_array(sections_->wizard, "reports") != nullptr;
}

int UsageHistory::days_since(TrackedRun run, int64_t today, int cap) const {
    const auto day = parse_day(helix::json_util::safe_string(sections_->last_run, run_key(run)));
    if (!day) {
        return cap;
    }
    return static_cast<int>(std::clamp<int64_t>(today - *day, 0, cap));
}

} // namespace helix::telemetry
