// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The load cell calibration as events in and commands out: Klipper's LOAD_CELL_CALIBRATE
// session (TARE, CALIBRATE GRAMS=n, ACCEPT, ABORT), its console answers, and what to save.
// No UI, no I/O; LoadCellRunner sends what it returns.
//
// Klipper refuses a weight that moves the reading less than 1% of the sensor's range,
// about 3 kg on a four-channel bed sensor, while the counts per gram it prints are already
// good far below that. When two readings agree, those are written to the config directly.

#include "json_fwd.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::load_cell {

inline constexpr const char* kSection = "load_cell_probe";
inline constexpr int kMinGrams = 200;
inline constexpr int kMaxGrams = 25000;
/// Two readings of one weight further apart than this fraction are not saved.
inline constexpr double kAgreement = 0.02;
/// The least a weight moves the printed percentage. An empty bed's noise moves it by about
/// 0.003, and 370 g moves a 300 kg cell by 0.12.
inline constexpr double kMinPercentChange = 0.05;

/// The status fields the app reads, subscribed on a printer with a load cell probe.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);

/// `// Load cell tare value: -1.00% (-334759)`
struct TareReply {
    double percent = 0.0;
    /// Unset when the parentheses hold anything but one count.
    std::optional<long long> counts;
};

/// `// Calibration value: -1.41% (-473078), Counts/gram: 108.06172, Total capacity: +/- 307.41Kg`
struct CalibrationReply {
    double percent = 0.0;
    double counts_per_gram = 0.0;
};

[[nodiscard]] std::optional<TareReply> parse_tare_reply(std::string_view line);
[[nodiscard]] std::optional<CalibrationReply> parse_calibration_reply(std::string_view line);

/// Whether a `reference_tare_counts` value, as configfile.settings or the status gives it,
/// is absent or one number. A printer that reads each channel on its own holds a list.
[[nodiscard]] bool holds_single_tare(const nlohmann::json& value);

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
    TooLight,     ///< under Klipper's 1% and not writable directly; see needed_grams()
    ReadingMoved, ///< two readings of the weight disagree
    NoAnswer,     ///< a command succeeded without the line it answers with
    SaveFailed,
    StillUncalibrated, ///< saved, and the printer still says it is not calibrated
};

enum class EndReason { None, JobStarted, Interrupted };

/// The values written to [load_cell_probe] in place of ACCEPT.
struct DirectWrite {
    double counts_per_gram = 0.0;
    long long reference_tare_counts = 0;
};

struct Actions {
    bool abort = false;  ///< send ABORT first; its answer does not matter
    std::string command; ///< send and report through command_done()
    bool save_config = false;
    std::optional<DirectWrite> write;
};

class Flow {
  public:
    [[nodiscard]] Stage stage() const {
        return stage_;
    }
    [[nodiscard]] bool busy() const {
        return step_ != Step::Idle || stage_ == Stage::Saving;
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
    /// The weight Klipper itself would take, rounded up to 100 g; 0 when it cannot be told.
    [[nodiscard]] int needed_grams() const {
        return needed_grams_;
    }
    /// The counts per gram a save keeps; 0 before there are any.
    [[nodiscard]] double counts_per_gram() const {
        return counts_per_gram_;
    }
    /// Whether a LOAD_CELL_CALIBRATE session may be open on the printer.
    [[nodiscard]] bool session_open() const {
        return session_open_;
    }

    /// Whether the config's reference_tare_counts takes one number. Unset means no, so a
    /// value that could not be read is never overwritten.
    void set_single_tare_config(bool single) {
        single_tare_config_ = single;
    }

    void begin(); ///< Setup to Empty; nothing is sent
    Actions bed_is_empty();
    Actions weigh(int grams);
    /// A line of the printer's console while a command runs.
    void line(std::string_view text);
    Actions command_done(bool ok, const std::string& error);
    Actions save();
    void saved(bool ok, const std::string& error);
    void verified(bool calibrated);
    /// The user left: ABORT for an open session.
    Actions leave();
    Actions job_started();
    Actions connection_lost();

  private:
    enum class Step { Idle, Start, Restart, Tare, Weigh, Again, Accept };

    Actions send(Step step, std::string command);
    Actions weigh_command(Step step);
    void refused(const std::string& error);
    Actions too_light();
    Actions end(EndReason reason);

    Stage stage_ = Stage::Setup;
    Step step_ = Step::Idle;
    Problem problem_ = Problem::None;
    EndReason end_reason_ = EndReason::None;
    std::string error_;
    std::optional<TareReply> tare_;
    std::optional<CalibrationReply> reply_;
    std::optional<double> first_reading_;
    bool single_tare_config_ = false;
    bool session_open_ = false;
    bool direct_ = false;
    bool accepted_ = false;
    int grams_ = 0;
    int needed_grams_ = 0;
    double counts_per_gram_ = 0.0;
};

} // namespace helix::load_cell
