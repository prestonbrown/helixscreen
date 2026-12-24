// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_guided_load_modal.cpp
 * @brief When the guided load opens, and which view each stage shows.
 *
 * Run with: ./build/bin/helix-tests "[guided_load]"
 */

#include "ui_guided_load_modal.h"

#include "../catch_amalgamated.hpp"

using helix::GuidedLoadStage;
using helix::ui::GuidedLoadModal;

TEST_CASE("GuidedLoadModal: opens unless a job is printing or preparing", "[guided_load]") {
    for (const PrintState open : {PrintState::Idle, PrintState::Complete, PrintState::Cancelled,
                                  PrintState::Error, PrintState::Paused}) {
        CHECK(GuidedLoadModal::opens_during(open));
    }
    CHECK_FALSE(GuidedLoadModal::opens_during(PrintState::Printing));
    CHECK_FALSE(GuidedLoadModal::opens_during(PrintState::Preparing));
}

TEST_CASE("GuidedLoadModal: each stage maps to the view that offers its buttons", "[guided_load]") {
    using View = GuidedLoadModal::View;
    CHECK(GuidedLoadModal::view_for(GuidedLoadStage::AwaitPush) == View::Push);
    CHECK(GuidedLoadModal::view_for(GuidedLoadStage::ConfirmOutput) == View::Confirm);
    CHECK(GuidedLoadModal::view_for(GuidedLoadStage::Feeding) == View::Working);
    CHECK(GuidedLoadModal::view_for(GuidedLoadStage::Finishing) == View::Working);
    CHECK(GuidedLoadModal::view_for(GuidedLoadStage::Heating) == View::Heating);
}
