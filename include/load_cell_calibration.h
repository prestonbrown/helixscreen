// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Load cell calibration for any firmware: what a printer's load cell reports, and one
// calibration as events in and commands out. No UI, no I/O; LoadCellRunner sends what a
// LoadCellSession returns and load_cell_overlay.xml draws it.
//
// A firmware is one Provider row in src/printer/load_cell_providers.cpp and one LoadCellSession
// subclass (include/load_cell_klipper.h). Everything else asks the functions here and never
// names a firmware's object, command or config key.

#include "json_fwd.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::load_cell {

inline constexpr int kMinGrams = 200;
inline constexpr int kMaxGrams = 25000;

/// Published on the load_cell_stage subject and matched in load_cell_overlay.xml.
enum class Stage : int {
    Setup = 0,
    Empty,  ///< waiting for an empty bed, then tares
    Place,  ///< waiting for the weight and what it weighs
    Result, ///< a usable value, not yet saved
    Saving,
    Saved,
    Ended,
};

/// What went wrong with the last thing asked; the stage says where the user is.
enum class Problem {
    None,
    Firmware,     ///< `error` holds the printer's own words
    Saturated,    ///< more load than the sensor reads
    Unchanged,    ///< the weight did not move the reading
    TooLight,     ///< the firmware needs a heavier one; see needed_grams()
    ReadingMoved, ///< two readings of the weight disagree
    NoAnswer,     ///< a command succeeded without the line it answers with
    SaveFailed,
    StillUncalibrated, ///< saved, and the printer still says it is not calibrated
};

enum class EndReason { None, JobStarted, Interrupted };

/// Keys of one config section, written in place of the firmware's own save.
struct ConfigWrite {
    std::string section;
    std::vector<std::pair<std::string, std::string>> values;
};

struct Actions {
    std::string cancel;  ///< send first; its answer does not matter
    std::string command; ///< send and report through command_done()
    bool save_config = false;
    std::optional<ConfigWrite> write;
};

/// One calibration run. The base owns what every firmware shares: the stages, a run that
/// ends early, and how a save comes back.
class LoadCellSession {
  public:
    virtual ~LoadCellSession() = default;

    [[nodiscard]] Stage stage() const {
        return stage_;
    }
    [[nodiscard]] bool busy() const {
        return waiting_ || stage_ == Stage::Saving;
    }
    [[nodiscard]] Problem problem() const {
        return problem_;
    }
    [[nodiscard]] const std::string& error() const {
        return error_;
    }
    [[nodiscard]] EndReason end_reason() const {
        return end_reason_;
    }
    [[nodiscard]] int grams() const {
        return grams_;
    }
    /// The weight the firmware itself would take, rounded up to 100 g; 0 when it cannot be told.
    [[nodiscard]] int needed_grams() const {
        return needed_grams_;
    }

    /// The status objects read_config() wants, queried when a run starts. Empty for none.
    [[nodiscard]] virtual nlohmann::json config_objects() const;
    virtual void read_config(const nlohmann::json& status);
    /// What the calibration history keeps next to the weight.
    [[nodiscard]] virtual nlohmann::json measured() const = 0;

    void begin(); ///< Setup to Empty; nothing is sent
    virtual Actions bed_is_empty() = 0;
    virtual Actions weigh(int grams) = 0;
    /// A line of the printer's console while a command runs.
    virtual void line(std::string_view text);
    virtual Actions command_done(bool ok, const std::string& error) = 0;
    virtual Actions save() = 0;
    void saved(bool ok, const std::string& error);
    void verified(bool calibrated);
    /// The user left: closes what is open on the printer.
    Actions leave();
    virtual Actions job_started();
    Actions connection_lost();

  protected:
    /// Closes what the firmware has open, once; empty when nothing is.
    virtual std::string close_command() = 0;

    Stage stage_ = Stage::Setup;
    Problem problem_ = Problem::None;
    std::string error_;
    bool waiting_ = false; ///< a command is out
    int grams_ = 0;
    int needed_grams_ = 0;

  private:
    Actions end(EndReason reason);
    EndReason end_reason_ = EndReason::None;
};

/// The status fields that say whether a load cell is calibrated, for this printer.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);
/// The same for every firmware, for a query made without knowing which one it is: a printer
/// leaves out the objects it does not have.
[[nodiscard]] nlohmann::json all_status_objects();
/// Whether the load cell in a status frame is calibrated; unset when the frame does not say.
[[nodiscard]] std::optional<bool> read_calibrated(const nlohmann::json& status);
/// The weight to fetch before starting, from a status answer to all_status_objects().
/// 0 when the printer has no load cell this app calibrates.
[[nodiscard]] int suggested_grams(const nlohmann::json& status);
/// A run for this printer, or null when it has no load cell this app calibrates.
[[nodiscard]] std::unique_ptr<LoadCellSession> make_session(const PrinterDiscovery& hw);

} // namespace helix::load_cell
