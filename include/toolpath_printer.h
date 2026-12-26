// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Prints a shipped toolpath (toolpath_print.h) on this printer: which filament it prints
// from, whether the printer can print it now, writing the file, uploading it, starting it
// and following its job. Whoever owns one decides what each event means to its screen.
// Main thread only.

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
};

class ToolpathPrinter {
  public:
    /// One toolpath to print, and what it asks for beyond the shared setup.
    struct Request {
        const toolpath::Model* model = nullptr;
        std::string asset;           ///< the toolpath, under the data root
        std::string thumbnail_asset; ///< its thumbnail comment block; empty for none
        std::string filename;        ///< uploaded and printed under this name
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

    void select_preset(int slot);
    [[nodiscard]] int preset() const {
        return preset_;
    }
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
    [[nodiscard]] tuning::MachineSetup machine_setup() const;
    /// Nothing is loaded and no lane is picked for the print to load.
    [[nodiscard]] bool needs_filament() const;

    // The printer

    [[nodiscard]] float nozzle_mm() const;
    /// @p fits: the part has room on the bed. @p has_toolpath: one ships for this nozzle.
    [[nodiscard]] ToolpathRefusal refusal(bool fits, bool has_toolpath) const;

    // The print

    /// Writes, uploads and starts the print. One print at a time. A refusal arrives through
    /// on_failed, possibly before this returns.
    void begin(const Request& request);
    /// Follow a print of @p filename an earlier run of the app started. True when the
    /// printer still names that file: the print ran, whatever became of it since.
    bool resume(const std::string& filename, double max_accel);
    /// Between begin() and the first report of the print, or its failure.
    [[nodiscard]] bool preparing() const {
        return preparing_;
    }
    /// The printer's own acceleration limit, read before the print; 0 when unknown.
    [[nodiscard]] double max_accel() const {
        return max_accel_;
    }

  private:
    [[nodiscard]] bool job_holds() const;
    void write(const toolpath::PrintJob& job, const std::string& dir);
    void upload(const std::string& local_path);
    void start();
    void fail(const std::string& reason);
    void delete_uploaded_file();
    /// The print file puts the limit back at its end, which a print cut short never reaches.
    void put_back_max_accel();
    void watch_job();
    /// The start can end without an answer: its job retired before the printer ran it.
    void watch_start(std::function<void(const std::string&)> on_failed);
    void on_print_state(PrintJobState job);

    PrinterState& state_;
    Events events_;
    int preset_ = 0;
    std::optional<int> lane_;
    std::optional<int> marks_lane_;
    Request request_;
    /// The tools the print file uses and the lane each one feeds from, for its start.
    std::map<int, int> routing_;
    double max_accel_ = 0.0;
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
