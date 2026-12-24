// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_tune_detail_overlay.h"

#include "ui_print_tune_overlay.h"

namespace helix::ui {

void PrintTuneDetailOverlay::on_activate() {
    OverlayBase::on_activate();
    get_print_tune_overlay().set_detail_active(true);
}

void PrintTuneDetailOverlay::on_deactivating(DeactivateReason) {
    if (auto* tune = helix::lazy_global_if_exists<PrintTuneOverlay>()) {
        tune->set_detail_active(false);
    }
}

} // namespace helix::ui
