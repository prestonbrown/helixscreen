// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Klipper's [load_cell_probe]: a LOAD_CELL_CALIBRATE session (TARE, CALIBRATE GRAMS=n,
// ACCEPT, ABORT), its console answers, and what to save.
//
// Klipper refuses a weight that moves the reading less than 1% of the sensor's range,
// about 3 kg on a four-channel bed sensor, while the counts per gram it prints are already
// good far below that. When two readings agree, those are written to the config directly.

#include "load_cell_calibration.h"

namespace helix::load_cell::klipper {

inline constexpr const char* kSection = "load_cell_probe";
/// Two readings of one weight further apart than this fraction are not saved.
inline constexpr double kAgreement = 0.02;
/// The least a weight moves the printed percentage. An empty bed's noise moves it by about
/// 0.003, and 370 g moves a 300 kg cell by 0.12.
inline constexpr double kMinPercentChange = 0.05;

/// `// Load cell tare value: -1.00% (-334759)`; Kalico says `value: 0 = -1.00% (-334759)` and
/// adds a `Channel N:` line for each channel of a sensor with several.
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

class KlipperSession : public LoadCellSession {
  public:
    /// Whether the config's reference_tare_counts takes one number. Unset means no, so a
    /// value that could not be read is never overwritten.
    void set_single_tare_config(bool single) {
        single_tare_config_ = single;
    }

    [[nodiscard]] nlohmann::json config_objects() const override;
    void read_config(const nlohmann::json& status) override;
    [[nodiscard]] nlohmann::json measured() const override;
    Actions bed_is_empty() override;
    Actions weigh(int grams) override;
    void line(std::string_view text) override;
    Actions command_done(bool ok, const std::string& error) override;
    Actions save() override;
    Actions job_started() override;

  protected:
    std::string close_command() override;

  private:
    enum class Step { Start, Restart, Tare, Weigh, Again, Accept };

    Actions send(Step step, std::string command);
    Actions weigh_command(Step step);
    void refused(const std::string& error);
    Actions too_light();

    Step step_ = Step::Start;
    std::optional<TareReply> tare_;
    std::optional<CalibrationReply> reply_;
    std::optional<double> first_reading_;
    bool single_tare_config_ = false;
    bool session_open_ = false;
    bool direct_ = false;
    bool accepted_ = false;
    double counts_per_gram_ = 0.0;
};

} // namespace helix::load_cell::klipper
