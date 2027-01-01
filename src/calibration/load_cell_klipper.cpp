// SPDX-License-Identifier: GPL-3.0-or-later

#include "load_cell_klipper.h"

#include "core/text_io.h"
#include "json_utils.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "hv/json.hpp"

namespace helix::load_cell::klipper {

namespace {

constexpr const char* kAbort = "ABORT";
constexpr std::string_view kAlreadyCalibrating = "Already Calibrating";
constexpr std::string_view kChannelLine = "// Channel ";
constexpr std::string_view kUnderOnePercent = "less than 1% different";

/// Consumes @p prefix from the front of @p text.
bool eat(std::string_view& text, std::string_view prefix) {
    if (text.substr(0, prefix.size()) != prefix) {
        return false;
    }
    text.remove_prefix(prefix.size());
    return true;
}

/// Consumes a decimal number from the front of @p text.
std::optional<double> eat_number(std::string_view& text) {
    const size_t end = std::min(text.find_first_not_of("+-.0123456789"), text.size());
    if (end == 0) {
        return std::nullopt;
    }
    const auto value = text_io::parse_leading<double>(text.substr(0, end));
    text.remove_prefix(end);
    return value;
}

/// `<percent>% (<counts>)`; counts stays unset unless the parentheses hold one integer.
std::optional<TareReply> eat_reading(std::string_view& text) {
    const auto percent = eat_number(text);
    if (!percent || !eat(text, "% (")) {
        return std::nullopt;
    }
    const size_t close = text.find(')');
    if (close == std::string_view::npos || close == 0) {
        return std::nullopt;
    }
    const std::string_view inside = text.substr(0, close);
    text.remove_prefix(close + 1);
    TareReply reading{*percent, std::nullopt};
    const size_t sign = inside.front() == '-' ? 1 : 0;
    if (inside.size() > sign &&
        inside.find_first_not_of("0123456789", sign) == std::string_view::npos) {
        reading.counts = text_io::parse_leading<long long>(inside);
    }
    return reading;
}

} // namespace

std::optional<TareReply> parse_tare_reply(std::string_view line) {
    if (!eat(line, "// Load cell tare value: ")) {
        return std::nullopt;
    }
    eat(line, "0 = "); // Kalico
    auto reading = eat_reading(line);
    return reading && line.empty() ? reading : std::nullopt;
}

std::optional<CalibrationReply> parse_calibration_reply(std::string_view line) {
    if (!eat(line, "// Calibration value: ")) {
        return std::nullopt;
    }
    const auto reading = eat_reading(line);
    if (!reading || !eat(line, ", Counts/gram: ")) {
        return std::nullopt;
    }
    const auto per_gram = eat_number(line);
    if (!per_gram || !eat(line, ",")) {
        return std::nullopt;
    }
    line.remove_prefix(std::min(line.find_first_not_of(' '), line.size()));
    if (!eat(line, "Total capacity: +/- ") || !eat_number(line) || line != "Kg") {
        return std::nullopt;
    }
    return CalibrationReply{reading->percent, *per_gram};
}

bool holds_single_tare(const nlohmann::json& value) {
    return value.is_null() || value.is_number();
}

Actions KlipperSession::send(Step step, std::string command) {
    step_ = step;
    waiting_ = true;
    Actions a;
    a.command = std::move(command);
    return a;
}

Actions KlipperSession::weigh_command(Step step) {
    reply_.reset();
    return send(step, fmt::format("CALIBRATE GRAMS={}", grams_));
}

Actions KlipperSession::bed_is_empty() {
    if (stage_ != Stage::Empty || busy()) {
        return {};
    }
    problem_ = Problem::None;
    tare_.reset();
    // A tare that failed left this run's session open.
    if (session_open_) {
        return send(Step::Tare, "TARE");
    }
    session_open_ = true;
    return send(Step::Start, "LOAD_CELL_CALIBRATE");
}

Actions KlipperSession::weigh(int grams) {
    if (stage_ != Stage::Place || busy()) {
        return {};
    }
    grams_ = grams;
    problem_ = Problem::None;
    first_reading_.reset();
    return weigh_command(Step::Weigh);
}

void KlipperSession::line(std::string_view text) {
    if (!waiting_) {
        return;
    }
    if (step_ == Step::Tare) {
        if (auto tare = parse_tare_reply(text)) {
            tare_ = tare;
        } else if (tare_ && text.find(kChannelLine) != std::string_view::npos) {
            // The counts were the channels' sum; the config takes one number for each.
            tare_->counts.reset();
        }
    } else if (step_ == Step::Weigh || step_ == Step::Again) {
        if (auto reply = parse_calibration_reply(text)) {
            reply_ = reply;
        }
    }
}

void KlipperSession::refused(const std::string& error) {
    if (error.find("saturated") != std::string::npos) {
        problem_ = Problem::Saturated;
    } else if (error.find("are the same") != std::string::npos) {
        problem_ = Problem::Unchanged;
    } else {
        problem_ = Problem::Firmware;
    }
    error_ = error;
}

Actions KlipperSession::command_done(bool ok, const std::string& error) {
    // A late answer to a run that ended.
    if (!waiting_) {
        return {};
    }
    waiting_ = false;
    const Step step = step_;
    switch (step) {
    case Step::Start:
    case Step::Restart:
        if (ok) {
            return send(Step::Tare, "TARE");
        }
        // Another screen or the console left a session open: close it, once.
        if (step == Step::Start && error.find(kAlreadyCalibrating) != std::string::npos) {
            Actions a = send(Step::Restart, "LOAD_CELL_CALIBRATE");
            a.cancel = kAbort;
            return a;
        }
        session_open_ = false;
        refused(error);
        break;
    case Step::Tare:
        if (ok && tare_) {
            stage_ = Stage::Place;
        } else if (ok) {
            problem_ = Problem::NoAnswer;
        } else {
            refused(error);
        }
        break;
    case Step::Weigh:
    case Step::Again:
        if (!ok && error.find(kUnderOnePercent) != std::string::npos && reply_) {
            return too_light();
        }
        if (!ok) {
            refused(error);
        } else if (!reply_) {
            problem_ = Problem::NoAnswer;
        } else {
            direct_ = false;
            counts_per_gram_ = reply_->counts_per_gram;
            stage_ = Stage::Result;
        }
        break;
    case Step::Accept:
        if (ok) {
            accepted_ = true;
            session_open_ = false;
            Actions a;
            a.save_config = true;
            return a;
        }
        stage_ = Stage::Result;
        problem_ = Problem::SaveFailed;
        error_ = error;
        break;
    }
    return {};
}

Actions KlipperSession::too_light() {
    const double value = reply_->counts_per_gram;
    const double change = tare_ ? std::fabs(reply_->percent - tare_->percent) : 0.0;
    // Noise on an empty bed also prints a positive value, and two of them can agree.
    if (change < kMinPercentChange) {
        problem_ = Problem::Unchanged;
        return {};
    }
    const bool writable =
        tare_ && tare_->counts && single_tare_config_ && grams_ >= kMinGrams && value > 0.0;
    if (!writable) {
        needed_grams_ = static_cast<int>(std::ceil(grams_ / change / 100.0 - 1e-9)) * 100;
        problem_ = Problem::TooLight;
        return {};
    }
    if (!first_reading_) {
        first_reading_ = value;
        return weigh_command(Step::Again);
    }
    if (std::fabs(value - *first_reading_) > kAgreement * *first_reading_) {
        problem_ = Problem::ReadingMoved;
        return {};
    }
    direct_ = true;
    counts_per_gram_ = value;
    stage_ = Stage::Result;
    return {};
}

Actions KlipperSession::save() {
    if (stage_ != Stage::Result || busy()) {
        return {};
    }
    problem_ = Problem::None;
    Actions a;
    if (direct_) {
        a.cancel = close_command();
        a.write = ConfigWrite{kSection,
                              {{"counts_per_gram", fmt::format("{:.5f}", counts_per_gram_)},
                               {"reference_tare_counts", fmt::format("{}", *tare_->counts)}}};
        stage_ = Stage::Saving;
    } else if (accepted_) {
        a.save_config = true;
        stage_ = Stage::Saving;
    } else {
        stage_ = Stage::Saving;
        return send(Step::Accept, "ACCEPT");
    }
    return a;
}

Actions KlipperSession::job_started() {
    // An accepted calibration only waits for its SAVE_CONFIG, which can follow the print.
    return accepted_ ? Actions{} : LoadCellSession::job_started();
}

std::string KlipperSession::close_command() {
    return std::exchange(session_open_, false) ? kAbort : "";
}

nlohmann::json KlipperSession::config_objects() const {
    return {{"configfile", json_util::string_array({"settings"})},
            {kSection, json_util::string_array({"reference_tare_counts"})}};
}

void KlipperSession::read_config(const nlohmann::json& status) {
    const auto* settings = json_util::find_path(status, "configfile", "settings");
    if (!settings) {
        return;
    }
    const auto single = [](const nlohmann::json* section) {
        const auto* value =
            section ? json_util::find_member(*section, "reference_tare_counts") : nullptr;
        return !value || holds_single_tare(*value);
    };
    single_tare_config_ = single(json_util::find_member(*settings, kSection)) &&
                          single(json_util::find_member(status, kSection));
}

nlohmann::json KlipperSession::measured() const {
    return {{"counts_per_gram", fmt::format("{:.5f}", counts_per_gram_)}};
}

} // namespace helix::load_cell::klipper
