// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"

#include <optional>

namespace helix::ui {

/**
 * @brief What tapping Service Mode does
 *
 * In service mode, leaves it. Otherwise asks first, saying what entering does
 * (light held on, heaters off, motors released, toolhead still powered), and
 * enters on confirm. A print that holds the machine refuses it with a toast that
 * says why, both on the tap and again on confirm.
 *
 * @param stored The caller's guard for the dialog; nullptr once it closes.
 * @param owner_token Gates the dialog's callbacks.
 */
void toggle_service_mode(WidgetRef& stored,
                         std::optional<LifetimeToken> owner_token = std::nullopt);

} // namespace helix::ui
