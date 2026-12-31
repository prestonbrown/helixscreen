// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Prints a shipped toolpath (toolpath_print.h), or a file its owner generates, on this printer:
// which filament it prints from, whether the printer can print it now, writing the file, uploading
// it, starting it and following its job. Whoever owns one decides what each event means to its
// screen. Main thread only.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "filament_mapper.h"
#include "toolpath_print.h"

#include <functional>
#include <lvgl.h>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;
class PrinterState;
enum class PrintJobState;
} // namespace helix

namespace helix::ui {

/// Why printing a toolpath is refused, or Ok.
enum class ToolpathRefusal : int {
    Ok = 0,
    DoesNotFit,
    NoToolpath, ///< none was sliced for this nozzle
    Filament,   ///< not 1.75 mm
    JobHoldsMachine,
    NotReady,
    StartCommands, ///< test_print_start_refusal() says why
    NoPreset,      ///< the loaded filament fits no preset and none is picked
};

/// Keeps the printer's own acceleration limit across every print of a shipped toolpath, the
/// ones started from the print history or by another client included. The print file sets
/// lower limits and puts the printer's back in its last lines, which a print cut short never
/// reaches. The limit is stored with the printer, so an app restart or a printer switch in
/// the middle of the print loses nothing. Lives as long as the printer's session.
class ToolpathAccelLimit {
  public:
    using OnLimit = std::function<void(double own, double live)>;
    using OnFailed = std::function<void(const std::string& reason)>;

    explicit ToolpathAccelLimit(PrinterState& state);
    ToolpathAccelLimit(const ToolpathAccelLimit&) = delete;
    ToolpathAccelLimit& operator=(const ToolpathAccelLimit&) = delete;

    /// The printer is ready: read what is stored and, with no job running, the limit it
    /// holds. Puts the limit back when a print was cut short while nothing watched.
    void load(IMoonrakerAPI& api);

    /// The printer's own limit and the one it holds now, on the main thread. A limit only a
    /// print file sets is never taken for the printer's own: the stored one is, else the
    /// configured one.
    void read(OnLimit on_limit, OnFailed on_failed);
    /// Takes @p own, read while no job runs, as the limit to put back. A limit read during
    /// one may be what homing or the start macro set for itself.
    void remember(double own);
    /// The printer's own limit as last read; 0: unknown.
    [[nodiscard]] double own() const {
        return own_;
    }

  private:
    void on_print_state(PrintJobState job);
    [[nodiscard]] bool names_toolpath_print() const;
    /// max_accel of the printer's configuration; 0 when it names none.
    void read_configured(std::function<void(double)> on_value, OnFailed on_failed);
    void put_back(double own);

    PrinterState& state_;
    double own_ = 0.0; ///< 0: unknown
    bool loaded_ = false;
    bool following_ = false;
    uint64_t load_gen_ = 0;
    ObserverGuard print_state_observer_;
    AsyncLifetimeGuard lifetime_;
};

/// The connected printer's, or null before its session is set up.
[[nodiscard]] ToolpathAccelLimit* get_toolpath_accel_limit();

class ToolpathPrinter {
  public:
    /// One toolpath to print, and what it asks for beyond the shared setup.
    struct Request {
        const toolpath::Model* model = nullptr;
        std::string asset;           ///< the toolpath, under the data root
        std::string thumbnail_asset; ///< its thumbnail comment block; empty for none
        std::string filename;        ///< uploaded and printed under this name
        /// Writes the whole file for a print made on the printer's own numbers, in place of
        /// model, asset and thumbnail. Runs off the main thread: it must own what it uses.
        std::function<std::string(const toolpath::PrintJob&)> generate;
        /// Why generate had no file for the printer's numbers, ready to show.
        std::string no_file_text;
        bool clear_skew = false;
        /// Keep the uploaded file once its print has ended.
        bool keep_file = false;
    };
    struct Events {
        std::function<void()> on_starting; ///< uploaded, about to be started
        std::function<void()> on_printing;
        /// Not started, or refused by the printer. @p reason is ready to show.
        std::function<void(const std::string& reason)> on_failed;
        std::function<void(PrintJobState)> on_ended;
    };

    ToolpathPrinter(PrinterState& state, Events events);
    ToolpathPrinter(const ToolpathPrinter&) = delete;
    ToolpathPrinter& operator=(const ToolpathPrinter&) = delete;

    // The filament

    /// Back to what is loaded, for a test that opens: the filament picked last time may be gone.
    void forget_filament_picks();
    void select_preset(int slot);
    /// The preset picked, else the one that fits the loaded filament: -1 when none does. The
    /// first when the loaded filament is not known.
    [[nodiscard]] int preset() const;
    /// The lanes a part can print from: loaded, reachable by a tool, and with known
    /// temperatures. Empty without a filament system, while it is bypassed, and on a tool
    /// changer, where the part prints from the mounted head: the presets apply there.
    [[nodiscard]] std::vector<helix::AvailableSlot> lanes() const;
    /// The other lanes whose filament prints and bonds like the part's.
    [[nodiscard]] std::vector<helix::AvailableSlot> marks_lanes() const;
    void select_lane(int slot) {
        lane_ = slot;
    }
    /// The lane for the part's markings; nullopt prints them with the part's filament.
    void select_marks_lane(std::optional<int> slot) {
        marks_lane_ = slot;
    }
    /// The part's lane: the one picked, else the loaded one, else the first.
    [[nodiscard]] std::optional<helix::AvailableSlot> lane() const;
    [[nodiscard]] std::optional<helix::AvailableSlot> marks_lane() const;
    /// The lane's material, else the preset's.
    [[nodiscard]] std::string material() const;
    /// The catalog product of that filament, "" when none is picked.
    [[nodiscard]] std::string catalog_id() const;
    [[nodiscard]] tuning::MachineSetup machine_setup() const;
    /// Moves that filament's flow by @p steps hundredths, for every test print of it.
    void step_flow(int steps);
    /// Nothing is loaded and no lane is picked for the print to load.
    [[nodiscard]] bool needs_filament() const;

    // The printer

    [[nodiscard]] float nozzle_mm() const;
    /// @p fits: the part has room on the bed. @p has_toolpath: one ships for this nozzle.
    [[nodiscard]] ToolpathRefusal refusal(bool fits, bool has_toolpath,
                                          bool any_diameter = false) const;

    // The print

    /// Writes, uploads and starts the print. One print at a time. A refusal arrives through
    /// on_failed, possibly before this returns.
    void begin(const Request& request);
    /// Follow a print of @p filename an earlier run of the app started. True when the
    /// printer still names that file: the print ran, whatever became of it since.
    bool resume(const std::string& filename);
    /// Between begin() and the first report of the print, or its failure.
    [[nodiscard]] bool preparing() const {
        return preparing_;
    }

  private:
    [[nodiscard]] bool job_holds() const;
    void write(const toolpath::PrintJob& job, const std::string& dir);
    void write_generated(const toolpath::PrintJob& job, const std::string& out);
    void written(bool ok, uint64_t gen, const std::string& local_path,
                 const std::string& reason = {});
    void upload(const std::string& local_path);
    void start();
    void fail(const std::string& reason);
    void delete_uploaded_file();
    void watch_job();
    void on_print_state(PrintJobState job);

    PrinterState& state_;
    Events events_;
    std::optional<int> preset_;
    std::optional<int> lane_;
    std::optional<int> marks_lane_;
    Request request_;
    /// The tools the print file uses and the lane each one feeds from, for its start.
    std::map<int, int> routing_;
    bool preparing_ = false;
    bool saw_printing_ = false;
    uint64_t gen_ = 0;
    ObserverGuard print_state_observer_;
    ObserverGuard start_observer_;
    AsyncLifetimeGuard lifetime_;
};

/// The lane list on @p trigger. @p extra_choice, when not null, adds an answer that names no
/// lane: @p on_pick then gets nullopt.
void pick_toolpath_lane(lv_obj_t* trigger, const std::vector<helix::AvailableSlot>& slots,
                        const std::optional<helix::AvailableSlot>& current,
                        const char* extra_choice,
                        std::function<void(std::optional<int> slot)> on_pick);

} // namespace helix::ui
