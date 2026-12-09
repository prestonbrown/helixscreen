// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "json_fwd.h"

#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::telemetry {

/// Dates telemetry needs across restarts, kept beside the device identity.
inline constexpr const char* kUsageHistoryFile = "telemetry_usage_history.json";

/// Whole days since 1970-01-01 UTC.
int64_t utc_day(std::time_t t);
/// @p day as "YYYY-MM-DD".
std::string day_string(int64_t day);
/// The day a "YYYY-MM-DD" string names; nullopt for anything else.
std::optional<int64_t> parse_day(std::string_view s);

/// The runs a print outcome reports the age of.
enum class TrackedRun { Coach, PaTower, Calibration };

/// The usage history file: dates only, plus the setup wizard run in progress.
///
/// It is written only while telemetry is on, apart from the wizard record,
/// which is kept from the first step so a run can be reported once the user
/// opts in. Not thread-safe: the main thread owns it.
class UsageHistory {
  public:
    explicit UsageHistory(std::string path = {});

    void set_path(std::string path) {
        path_ = std::move(path);
    }
    const std::string& path() const {
        return path_;
    }

    /// Reads the file; a missing or unreadable file leaves an empty history.
    void load();
    /// Writes the file. False when the write failed.
    bool save() const;
    /// Deletes the file and forgets everything in it.
    void erase();

    /// The day the history began, stamped @p today the first time it is asked.
    int64_t first_seen_day(int64_t today);

    /// Marks @p key used on @p today. Returns the whole days since the
    /// history began the first time a key is marked, and nullopt after.
    std::optional<int> mark_first_use(std::string_view key, int64_t today);

    void mark_run(TrackedRun run, int64_t today);
    /// Whole days since @p run last ran, capped at @p cap; @p cap when it never ran.
    int days_since(TrackedRun run, int64_t today, int cap) const;

    /// When a wizard event happened. A run's duration adds up monotonic time
    /// within one process (@p process, unique per process); the wall clock,
    /// which setup itself may set, only bridges a restart, capped at
    /// kWizardRestartBridgeSec.
    struct WizardTime {
        int64_t wall_sec = 0;
        int64_t mono_sec = 0;
        std::string process;
    };
    static constexpr int64_t kWizardRestartBridgeSec = 3600;

    /// A full setup wizard run showed @p step, the @p order-th step of the
    /// wizard, at @p at. The first step of a run starts it.
    void wizard_step(std::string_view step, int order, const WizardTime& at);
    /// Ends the open run as finished at @p at and hands back every run waiting
    /// to be reported, oldest first; they are forgotten here.
    std::vector<nlohmann::json> wizard_finish(const WizardTime& at);
    /// A run the last process left open ends as abandoned at the step it showed.
    void wizard_abandon_open();
    /// The abandoned runs waiting to be reported, oldest first; forgotten here.
    std::vector<nlohmann::json> take_wizard_reports();
    /// True while a wizard run is open or a finished one waits to be reported.
    bool has_wizard_state() const;

  private:
    std::string path_;
    std::optional<int64_t> first_seen_;
    /// The file's JSON sections, kept out of this header. The constructor sets
    /// the deleter, so destroying one needs nothing from usage_history.cpp (the
    /// firmware, which leaves that file out, still destroys an unbuilt one).
    struct Sections;
    std::unique_ptr<Sections, void (*)(Sections*)> sections_{nullptr, nullptr};
};

} // namespace helix::telemetry
