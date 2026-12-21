// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_config_restart_offer.h"

#include "toast_manager_test_access.h"

/// Leaves no restart offer, restart action, lifecycle watch or toast behind
/// when it goes out of scope, a failed REQUIRE included.
struct ConfigRestartOfferScope {
    ConfigRestartOfferScope() = default;
    ConfigRestartOfferScope(const ConfigRestartOfferScope&) = delete;
    ConfigRestartOfferScope& operator=(const ConfigRestartOfferScope&) = delete;
    ~ConfigRestartOfferScope() {
        helix::ui::reset_config_restart_offer_for_test();
        ToastManagerTestAccess::clear(ToastManager::instance());
    }
};
