// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_select_login_refused.cpp
 * @brief A file list that fails because Moonraker refused the login raises no
 *        refresh error of its own: the refusal already says why.
 */

#include "ui_panel_print_select.h"

#include "../test_helpers/print_select_panel_fixture.h"
#include "../ui_test_utils.h"
#include "moonraker_auth.h"
#include "moonraker_error.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class LoginRefusedListFixture : private PrintSelectGlobalStateReset,
                                public PrintSelectPanelFixture {
  public:
    ~LoginRefusedListFixture() override {
        moonraker_auth::set_credential({});
    }

    /// Fails the next directory listing the way a refused login does, then refreshes.
    void refresh_with_failed_listing() {
        mock_client_.fail_next("server.files.get_directory",
                               MoonrakerError::unknown("Unauthorized"));
        panel_->refresh_files(/*force=*/true);
        drain();
        REQUIRE(mock_client_.call_count("server.files.get_directory") > 0);
    }

    bool failure_shown() {
        lv_obj_t* banner = lv_obj_find_by_name(panel_obj_, "listing_failed_banner");
        REQUIRE(banner != nullptr);
        return !lv_obj_has_flag(banner, LV_OBJ_FLAG_HIDDEN);
    }
};

} // namespace

TEST_CASE_METHOD(LoginRefusedListFixture,
                 "Print select: a failed listing shows on the panel until one succeeds",
                 "[print_select][api-key]") {
    refresh_with_failed_listing();
    CHECK(failure_shown());
    panel_->refresh_files(/*force=*/true);
    drain();
    CHECK_FALSE(failure_shown());
}

TEST_CASE_METHOD(LoginRefusedListFixture,
                 "Print select: a listing failed by a refused login adds no refresh error",
                 "[print_select][api-key]") {
    moonraker_auth::set_credential({"printer.lan", 7125, ""});
    moonraker_auth::mark_unauthorized();
    REQUIRE(moonraker_auth::unauthorized());

    refresh_with_failed_listing();
    CHECK_FALSE(failure_shown());
}
