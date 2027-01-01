// SPDX-License-Identifier: GPL-3.0-or-later

#include "load_cell_calibration.h"

#include "hv/json.hpp"

namespace helix::load_cell {

nlohmann::json Session::config_objects() const {
    return nlohmann::json::object();
}

void Session::read_config(const nlohmann::json& /*status*/) {}

void Session::line(std::string_view /*text*/) {}

void Session::begin() {
    if (stage_ == Stage::Setup) {
        stage_ = Stage::Empty;
    }
}

void Session::saved(bool ok, const std::string& error) {
    if (stage_ != Stage::Saving || ok) {
        return;
    }
    stage_ = Stage::Result;
    problem_ = Problem::SaveFailed;
    error_ = error;
}

void Session::verified(bool calibrated) {
    if (stage_ != Stage::Saving) {
        return;
    }
    stage_ = calibrated ? Stage::Saved : Stage::Result;
    problem_ = calibrated ? Problem::None : Problem::StillUncalibrated;
}

Actions Session::leave() {
    // A save under way finishes on its own: its next answer may still ask for a config save.
    if (stage_ == Stage::Saving) {
        return {};
    }
    Actions a;
    a.cancel = close_command();
    waiting_ = false;
    return a;
}

Actions Session::end(EndReason reason) {
    // A save under way owns the outcome; the printer may restart during it.
    if (stage_ == Stage::Saving || stage_ == Stage::Saved || stage_ == Stage::Ended) {
        return {};
    }
    stage_ = Stage::Ended;
    end_reason_ = reason;
    return leave();
}

Actions Session::job_started() {
    return end(EndReason::JobStarted);
}

Actions Session::connection_lost() {
    Actions a = end(EndReason::Interrupted);
    // What was open on the printer does not outlive it, and nothing can be sent.
    a.cancel.clear();
    return a;
}

} // namespace helix::load_cell
