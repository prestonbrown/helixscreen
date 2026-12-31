// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "json_fwd.h"
#include "lane_pressure_advance.h"
#include "spoolman_types.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace helix {
class AmsBackend;
class FileStartFactsLoader;
struct SlotInfo;
struct FileAnalysisRecord;
class IMoonrakerAPI;
} // namespace helix

namespace helix::lane_pa {

/**
 * @brief Sets an extruder's pressure advance when a lane's spool starts feeding it, at idle.
 *
 * What counts as "starts feeding": per extruder, the lane feeding its representative tool
 * (the active tool where it prints through the extruder) or that lane's spool link changes.
 * The first look after attach() only records what feeds each extruder: a reconnect must not
 * overwrite a K set by hand. Spoolman's notify_active_spool_set arrives through
 * on_spoolman_spool(). Never during a print: mid-print lane changes are the Klipper
 * companion's. The decision is decide_activation(). Main thread only.
 */
class LanePaApplier {
  public:
    /// Where the chosen K goes: (extruder name, K).
    using Sender = std::function<void(const std::string&, float)>;

    static LanePaApplier& instance();

    /// Observe the lanes and the active tool. Restarts the baseline.
    void attach();
    /// Drop the observers and any fetch still in flight.
    void detach();

    /// Compare what feeds each extruder with the last look and apply where it changed.
    void on_lanes_changed();

    /// Moonraker named @p spool the active spool: apply the K of the lane holding it, else the
    /// spool's filament K, to the extruder it feeds.
    void on_spoolman_spool(const SpoolInfo& spool);

    /// Replace where K goes; an empty function restores the Moonraker send. For tests.
    void set_sender(Sender sender);

    /// Fold a status frame in: the lane table companion's `available`.
    void update_from_status(const nlohmann::json& status);
    [[nodiscard]] bool companion_available() const {
        return companion_available_;
    }

    /// The screen is starting @p filename (gcodes-relative): load the job's lane table into the
    /// Klipper companion so each lane's K applies at its change. Nothing is loaded when the
    /// companion is missing, the file sets pressure advance itself, or nothing says it does
    /// not: the plugin's analysis where it has the file's record, else the file's own bytes. Rows
    /// are a table only: loading one changes no K.
    ///
    /// @p proceed is the screen's print start. It runs once, on the main thread, after the
    /// table's last script is acknowledged, so the companion's rows are in before PRINT_START
    /// reads them; at once when there is no table to load, and after kTableWaitMs at the
    /// latest. A held start that is dropped instead (detach(), a later on_job_start(), a job
    /// started elsewhere) never runs @p proceed; @p dropped runs in its place.
    void on_job_start(IMoonrakerAPI* api, const std::string& filename,
                      std::function<void()> proceed = {}, std::function<void()> dropped = {});

    /// The longest a print start waits for the lane table.
    static constexpr uint32_t kTableWaitMs = 4000;

    /// What @p filename's analysis says: with a file that leaves pressure advance to the
    /// printer, build the table and send it. Public for the tests; on_job_start() calls it.
    void on_analysis(IMoonrakerAPI* api, const std::string& filename,
                     const FileAnalysisRecord& record);

    /// What the running job's analysis said about pressure advance; unset while unknown or idle.
    [[nodiscard]] std::optional<bool> job_sets_pressure_advance() const {
        return job_sets_pa_;
    }
    /// Look up the configured Ks and the Spoolman filament Ks of the lanes now feeding, for
    /// the source line at idle; the table's own lookup fills the same maps. @p done runs on
    /// the main thread when they are in.
    void refresh_lookups(IMoonrakerAPI* api, std::function<void()> done = {});
    /// The configured K of @p extruder, once a lookup has read it.
    [[nodiscard]] std::optional<float> config_k(const std::string& extruder) const;
    /// The Spoolman filament K of @p spool_id, once a lookup has fetched it.
    [[nodiscard]] std::optional<float> filament_k(int spool_id) const;

    /// A job began on the printer without this screen starting it: load its table the same way.
    void on_print_state_changed();

    /// Where the companion's G-code goes; an empty function restores the Moonraker send. For tests.
    /// Calls @p done on the main thread once the script has run (or failed).
    using ScriptSender = std::function<void(const std::string&, std::function<void()> done)>;
    void set_script_sender(ScriptSender sender);
    /// The rows the table last sent for the running job, by lane name ("" extruder when none).
    [[nodiscard]] std::map<std::string, std::pair<std::string, float>> sent_rows() const;

  private:
    LanePaApplier();
    ~LanePaApplier();

    /// What feeds one extruder: the representative tool and its lane's spool link.
    struct Feeding {
        int tool = -1;
        int slot = -1;
        int spoolman_id = 0;
        int local_spool_id = 0;
        bool operator==(const Feeding& o) const {
            return tool == o.tool && slot == o.slot && spoolman_id == o.spoolman_id &&
                   local_spool_id == o.local_spool_id;
        }
    };

    /// Ask the end of @p filename what it sets, and load the table or drop it on the answer.
    /// @p asked is the tick the job's start first asked what the file sets.
    void read_footer(IMoonrakerAPI* api, const std::string& filename, uint32_t asked);

    /// The footer's @p record leaves pressure advance to the printer. The file's first commands
    /// must not say otherwise (a calibration print writes its values there) before it is used.
    /// An answer more than kTableWaitMs past @p asked loads nothing.
    void read_start(IMoonrakerAPI* api, const std::string& filename,
                    const FileAnalysisRecord& record, uint32_t asked);
    /// No table for @p filename: empty the companion's and release the held start.
    void skip_table(const std::string& filename, const char* why);

    /// Decide and send. @p may_fetch lets a lane with a Spoolman spool and no K of its own
    /// fetch the filament's once.
    void apply(const std::string& extruder, const SlotInfo* lane, int slot,
               std::optional<float> filament_k, bool may_fetch, const std::string& why);
    void send(const std::string& extruder, float k);
    void fetch_filament_k_then_apply(const std::string& extruder, int slot, int spoolman_id,
                                     const std::string& why);

    /// The running or about-to-run job's table and what it was built from.
    struct JobTable {
        std::string file;
        std::set<int> tools; ///< G-code tools the file prints with
        std::map<std::string, std::pair<std::string, float>> sent; ///< lane -> (extruder, K)
        bool table_started = false;                                ///< CLEAR sent, rows may follow
        bool seen_holding = false; ///< the printer has held a job for it
    };
    /// Look up the Spoolman filament Ks of @p spools and the configured Ks of @p extruders into
    /// filament_k_ and config_k_, then run @p done on the main thread.
    void fetch_lookups(IMoonrakerAPI* api, const std::set<std::string>& extruders,
                       const std::set<int>& spools, std::function<void()> done);
    void begin_job(IMoonrakerAPI* api, const std::string& file, const std::set<int>& tools);
    /// Build the table from the lanes as they stand and send the rows that changed.
    void send_table();
    /// Empty the companion's table, when it is there.
    void withdraw_table();
    /// The preparing job ended: drop a table whose start never printed.
    void on_preparing_retired();
    void send_script(const std::string& gcode, std::function<void()> done = {});
    /// Run the print start that on_job_start() is holding, if any.
    void release_start();
    /// End the print start that on_job_start() is holding, if any, without running it.
    void drop_start();

    /// The print start on_job_start() holds back. It ends once: fired by whichever of the
    /// table's acknowledgment or the timer gets there first, or dropped.
    struct StartGate {
        std::function<void()> proceed;
        std::function<void()> dropped;
        void fire() {
            dropped = nullptr;
            if (auto go = std::move(proceed)) {
                proceed = nullptr;
                go();
            }
        }
        void drop() {
            proceed = nullptr;
            if (auto end = std::move(dropped)) {
                dropped = nullptr;
                end();
            }
        }
    };
    std::shared_ptr<StartGate> start_gate_;

    std::unique_ptr<FileStartFactsLoader> footer_reader_;
    ObserverGuard slots_observer_;
    ObserverGuard tool_observer_;
    ObserverGuard state_observer_;
    ObserverGuard preparing_observer_;
    bool companion_available_ = false;
    std::optional<JobTable> job_;
    std::map<std::string, float> config_k_; ///< extruder -> its configured K
    std::map<int, float> filament_k_;       ///< Spoolman spool id -> its filament's K
    /// The file on_job_start last looked at, until its job ends: a resume does not look again.
    std::string considered_file_;
    std::optional<bool> job_sets_pa_;
    bool reads_out_ = false; ///< what the file sets has been asked and not yet answered
    uint64_t job_generation_ = 0;
    ScriptSender script_sender_;
    std::map<std::string, Feeding> seen_;
    bool baselined_ = false;
    Sender sender_;
    AsyncLifetimeGuard lifetime_;
};

/// @p value as one extended G-code parameter value: written bare when plain, else in double
/// quotes with `"` and `\` escaped, which current Klipper's and Kalico's `shlex` reading of
/// `KEY=value` takes back whole (a space, `=`, quote, `#`, `;` included). Older Klipper (the
/// `extended_r` regex reader, as on stock Creality K1 firmware) ends the parameters at `#`, `;`
/// or `*` even inside quotes: such a name is refused there as a malformed command, and that
/// job loads no table. Nullopt when the value is empty or holds a control character, which
/// would end the command.
[[nodiscard]] std::optional<std::string> script_param(const std::string& value);

/// The name the companion's rows key the lane at @p slot by, feeding G-code tool @p tool:
/// what the backend's status names as loaded (ILoadedLaneKey). Empty for a backend whose
/// status names no loaded lane.
[[nodiscard]] std::string lane_key(const AmsBackend& backend, int slot, int tool);

/// The one applier.
[[nodiscard]] LanePaApplier& applier();

} // namespace helix::lane_pa
