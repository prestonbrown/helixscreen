// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "calibration_history_store.h"
#include "hardware_validator.h"
#include "remote_screen_http_server.h"

#include <functional>

/// Web Setup's read-only history (docs/devel/plans/2026-12-01-web-setup-phase4-design.md,
/// slice 4).
namespace helix::web_setup {

/// What `GET setup/api/history` shows, gathered on the UI thread.
struct HistorySources {
    const calibration::History* calibration = nullptr;
    bool calibration_loaded = false;
    const HardwareValidationResult* hardware = nullptr;
};

/// The `GET setup/api/history` answer for @p src: calibration results in catalog order,
/// and the hardware validation as Hardware Health lists it. Translates with lv_tr.
SetupReply history_reply(const HistorySources& src);

/// The app's sources: CalibrationHistory and the printer's last hardware validation.
/// UI thread.
HistorySources app_history_sources();

} // namespace helix::web_setup
