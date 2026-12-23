// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Application's soft-restart entry points. The real teardown and rebuild would hand every
// later test rebuilt singletons, so PrinterSession::Restart's hooks record them instead.

#include "ams_state.h"
#include "app_globals.h"
#include "application_test_fixture.h"
#include "config.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_cache_registry.h"
#include "spool_save_queue.h"
#include "test_helpers/application_test_access.h"
#include "test_helpers/config_test_access.h"
#include "test_helpers/printer_cache_registry_test_access.h"
#include "test_helpers/toast_log.h"
#include "test_helpers/update_queue_test_access.h"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "../../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

constexpr const char* kProbeName = "ApplicationPrinterSwitchTestProbe";

/**
 * @brief Two-printer config + a per-printer cache-invalidation counter
 *
 * "alpha" is active; "beta" is the switch target. Config::remove_printer() refuses to
 * drop the last printer, so the add-wizard cases add a third rather than reusing beta.
 */
class PrinterSwitchFixture : public ApplicationTestFixture {
  public:
    PrinterSwitchFixture() {
        cfg_ = helix::Config::get_instance();
        REQUIRE(cfg_ != nullptr);

        nlohmann::json data;
        data["config_version"] = 3;
        data["active_printer_id"] = "alpha";
        data["printers"]["alpha"]["printer_name"] = "Alpha";
        data["printers"]["beta"]["printer_name"] = "Beta";
        helix::ConfigTestAccess::data(*cfg_) = data;
        helix::ConfigTestAccess::active_printer_id(*cfg_) = "alpha";
        helix::ConfigTestAccess::read_only_mode(*cfg_) = false;

        // Count per-printer cache invalidations without caring who triggers them.
        helix::PrinterCacheRegistry::instance().register_invalidator(
            kProbeName, [this]() { ++invalidations_; });

        // ~Application() calls shutdown() unconditionally, which tears down
        // TelemetryManager / UpdateChecker / SoundManager / NavigationManager and the
        // UpdateQueue. This Application was never run(), so there is nothing to release.
        ApplicationTestAccess::neutralize_destructor(app_);
        ApplicationTestAccess::set_config(app_, cfg_);
        record_restart_hooks();
    }

    ~PrinterSwitchFixture() override {
        // The registry outlives the fixture; the invalidator closes over `this`.
        helix::PrinterCacheRegistry::instance().clear();
        set_wizard_cancel_callback(nullptr);
        // Queued work closes over app_, so drop it rather than run it. The restart
        // cancel_add_printer_wizard() posts to the next tick is skipped once app_'s
        // AsyncLifetimeGuard is gone.
        helix::ui::UpdateQueueTestAccess::discard_pending(helix::ui::UpdateQueue::instance());
    }

    /// Remove the persisted settings file so its later existence proves a save() ran.
    void forget_persisted_settings() const {
        std::error_code ec;
        std::filesystem::remove(helix::ConfigTestAccess::path(*cfg_), ec);
    }

    [[nodiscard]] bool settings_persisted() const {
        std::error_code ec;
        return std::filesystem::exists(helix::ConfigTestAccess::path(*cfg_), ec);
    }

    [[nodiscard]] std::vector<std::string> printer_ids() const {
        return cfg_->get_printer_ids();
    }

    [[nodiscard]] bool has_printer(const std::string& id) const {
        auto ids = printer_ids();
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    }

    /// Replaces the teardown / rebuild / land-home work with recorders: the real ones
    /// rebuild the whole application. Each hook logs its name, and teardown and rebuild also
    /// snapshot what the state machine had arranged by then.
    void record_restart_hooks() {
        helix::PrinterSession::Restart hooks;
        hooks.teardown = [this]() {
            events_.push_back("teardown");
            active_at_teardown_ = cfg_->get_active_printer_id();
            invalidations_at_teardown_ = invalidations_;
            latch_in_teardown_ = ApplicationTestAccess::soft_restart_in_progress(app_);
            // The real teardown clears the cancel callback.
            set_wizard_cancel_callback(nullptr);
        };
        hooks.rebuild = [this]() {
            events_.push_back("rebuild");
            cancel_callback_at_rebuild_ = get_wizard_cancel_callback() != nullptr;
            latch_in_rebuild_ = ApplicationTestAccess::soft_restart_in_progress(app_);
            if (rebuild_throws_) {
                throw std::runtime_error("rebuild failed");
            }
            return true;
        };
        hooks.land_home = [this]() { events_.push_back("home"); };
        ApplicationTestAccess::set_restart_hooks(app_, std::move(hooks));
    }

    // The restart paths fire the real registry, so it starts empty: registrations
    // other tests left behind can capture objects that no longer exist.
    helix::ScopedPrinterCacheRegistry scoped_registry_;
    helix::Config* cfg_ = nullptr;
    Application app_;
    int invalidations_ = 0;

    std::vector<std::string> events_;
    std::string active_at_teardown_;
    int invalidations_at_teardown_ = -1;
    bool latch_in_teardown_ = false;
    bool latch_in_rebuild_ = false;
    bool cancel_callback_at_rebuild_ = false;
    bool rebuild_throws_ = false;
};

} // namespace

// switch_printer() and cancel_add_printer_wizard() — re-entrancy latch

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "PrinterSession: switch and cancel are ignored while a soft restart is running",
                 "[application][switch_printer]") {
    cfg_->add_printer("printer-3", nlohmann::json{{"wizard_completed", false}});
    REQUIRE(cfg_->set_active_printer("printer-3"));
    ApplicationTestAccess::wizard_previous_printer_id(app_) = "alpha";
    ApplicationTestAccess::soft_restart_in_progress(app_) = true;
    forget_persisted_settings();

    ApplicationTestAccess::switch_printer(app_, "beta");
    ApplicationTestAccess::cancel_add_printer_wizard(app_);

    // Recovery state survives for a later cancel, and the latch is the outer restart's to clear.
    CHECK(ApplicationTestAccess::wizard_previous_printer_id(app_) == "alpha");
    CHECK(ApplicationTestAccess::soft_restart_in_progress(app_));
    CHECK(has_printer("printer-3"));
    CHECK(cfg_->get_active_printer_id() == "printer-3");
    CHECK(cfg_->df() == "/printers/printer-3/");
    CHECK(invalidations_ == 0);
    CHECK_FALSE(settings_persisted());
}

// switch_printer() — unknown printer id

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "PrinterSession::switch_printer rejects an unknown printer without mutating state",
                 "[application][switch_printer]") {
    forget_persisted_settings();

    ApplicationTestAccess::switch_printer(app_, "no-such-printer");

    CHECK(cfg_->get_active_printer_id() == "alpha");
    CHECK(cfg_->df() == "/printers/alpha/");
    CHECK(has_printer("alpha"));
    CHECK(has_printer("beta"));

    CHECK_FALSE(settings_persisted());

    // Cache invalidation comes after validation: PrinterCacheRegistry depends on df().
    CHECK(invalidations_ == 0);

    // A stuck latch would make every later switch a silent no-op.
    CHECK_FALSE(ApplicationTestAccess::soft_restart_in_progress(app_));
}

// cancel_add_printer_wizard() — recovery surgery

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "PrinterSession::cancel_add_printer_wizard restores and saves at once, and "
                 "restarts only after the click handler returns",
                 "[application][switch_printer]") {
    // TEST_MIRROR_OK: the precondition add_printer_via_wizard() leaves behind.
    cfg_->add_printer("printer-3", nlohmann::json{{"wizard_completed", false}});
    REQUIRE(cfg_->set_active_printer("printer-3"));
    ApplicationTestAccess::wizard_previous_printer_id(app_) = "alpha";
    forget_persisted_settings();

    ApplicationTestAccess::cancel_add_printer_wizard(app_);

    CHECK_FALSE(has_printer("printer-3"));
    CHECK(cfg_->get_active_printer_id() == "alpha");
    CHECK(cfg_->df() == "/printers/alpha/");
    CHECK(has_printer("beta"));
    // Persisted now: a crash before the teardown must not boot the abandoned printer.
    CHECK(settings_persisted());
    CHECK(ApplicationTestAccess::wizard_previous_printer_id(app_).empty());

    // The teardown is deferred: this runs from a wizard button, whose widgets it deletes.
    CHECK(events_.empty());
    CHECK(invalidations_ == 0);
    const auto exceptions_before = helix::ui::UpdateQueueTestAccess::callback_exception_count();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(events_.empty());
    lv_timer_handler();

    CHECK(helix::ui::UpdateQueueTestAccess::callback_exception_count() == exceptions_before);
    CHECK(events_ == std::vector<std::string>{"teardown", "rebuild", "home"});
    CHECK(active_at_teardown_ == "alpha");
    CHECK(invalidations_at_teardown_ == 1);
    CHECK(latch_in_teardown_);
    CHECK_FALSE(ApplicationTestAccess::soft_restart_in_progress(app_));
}

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "PrinterSession::cancel_add_printer_wizard is inert without recovery state",
                 "[application][switch_printer]") {
    cfg_->add_printer("printer-3", nlohmann::json{{"wizard_completed", false}});
    REQUIRE(cfg_->set_active_printer("printer-3"));
    ApplicationTestAccess::wizard_previous_printer_id(app_).clear();
    forget_persisted_settings();

    ApplicationTestAccess::cancel_add_printer_wizard(app_);

    // No stashed previous id means this cancel does not belong to an add-printer flow.
    // Acting anyway would remove whatever printer happens to be active.
    CHECK(has_printer("printer-3"));
    CHECK(cfg_->get_active_printer_id() == "printer-3");
    CHECK_FALSE(settings_persisted());
    CHECK(invalidations_ == 0);
}

// Discovery session state across a printer scope

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "Application: a new printer scope's first discovery counts as a hardware change "
                 "even when its fingerprint matches the previous printer's",
                 "[application][switch_printer][discovery]") {
    constexpr size_t kSameHardware = 0xABCD;

    REQUIRE(ApplicationTestAccess::note_hardware_fingerprint(app_, kSameHardware));
    // A reconnect to the same printer with unchanged hardware stays a no-op.
    REQUIRE_FALSE(ApplicationTestAccess::note_hardware_fingerprint(app_, kSameHardware));

    ApplicationTestAccess::type_mismatch_shown(app_) = true;
    ApplicationTestAccess::hardware_setup_prompt_shown(app_) = true;

    ApplicationTestAccess::reset_discovery_session(app_);

    CHECK(ApplicationTestAccess::note_hardware_fingerprint(app_, kSameHardware));
    CHECK_FALSE(ApplicationTestAccess::type_mismatch_shown(app_));
    CHECK_FALSE(ApplicationTestAccess::hardware_setup_prompt_shown(app_));
}

// Success paths: the order the soft restart runs its steps in

TEST_CASE_METHOD(
    PrinterSwitchFixture,
    "PrinterSession::switch_printer drops caches, tears down, rebuilds, then lands home",
    "[application][switch_printer]") {
    ApplicationTestAccess::switch_printer(app_, "beta");

    CHECK(events_ == std::vector<std::string>{"teardown", "rebuild", "home"});
    // df() has already moved to the new printer and every per-printer cache has been
    // dropped by the time the teardown runs.
    CHECK(active_at_teardown_ == "beta");
    CHECK(invalidations_at_teardown_ == 1);
    CHECK(settings_persisted());
    // The latch covers the whole restart and is released after it.
    CHECK(latch_in_teardown_);
    CHECK(latch_in_rebuild_);
    CHECK_FALSE(ApplicationTestAccess::soft_restart_in_progress(app_));
}

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "a spool change still being saved at a printer switch is given up before the "
                 "teardown and reported after the rebuild",
                 "[application][switch_printer][live_save]") {
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, get_printer_state());
    const helix::test::ToastLog toasts;
    auto& queue = helix::ui::SpoolSaveQueue::instance();

    helix::ui::SpoolChange change;
    change.lane_label = "Gate 1";
    change.backend_generation = helix::AmsState::instance().backend_generation();
    change.api = &api;
    change.seen.spoolman_id = change.base.spoolman_id = change.wanted.spoolman_id = 7;
    change.read_target = [seen = change.seen] { return seen; };
    change.details_patch["location"] = "Shelf B";
    client.defer_next("server.spoolman.proxy");
    queue.submit(change);
    REQUIRE(queue.busy(change.slot_index));

    bool busy_at_teardown = true;
    size_t toasts_at_rebuild = 99;
    helix::PrinterSession::Restart hooks;
    hooks.teardown = [&] { busy_at_teardown = queue.busy(change.slot_index); };
    hooks.rebuild = [&] {
        toasts_at_rebuild = toasts.shown.size();
        return true;
    };
    hooks.land_home = [] {};
    ApplicationTestAccess::set_restart_hooks(app_, std::move(hooks));
    ApplicationTestAccess::switch_printer(app_, "beta");

    CHECK_FALSE(busy_at_teardown);
    CHECK(toasts_at_rebuild == 0);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message == "Gate 1: Not saved: the printer changed.");
}

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "PrinterSession::switch_printer releases the latch when the rebuild throws",
                 "[application][switch_printer]") {
    rebuild_throws_ = true;

    CHECK_THROWS_AS(ApplicationTestAccess::switch_printer(app_, "beta"), std::runtime_error);
    CHECK_FALSE(ApplicationTestAccess::soft_restart_in_progress(app_));
    // A stuck latch would make this a silent no-op.
    rebuild_throws_ = false;
    events_.clear();
    ApplicationTestAccess::switch_printer(app_, "alpha");
    CHECK(events_ == std::vector<std::string>{"teardown", "rebuild", "home"});
}

TEST_CASE_METHOD(PrinterSwitchFixture,
                 "PrinterSession::add_printer_via_wizard arms the cancel callback between teardown "
                 "and rebuild",
                 "[application][switch_printer]") {
    ApplicationTestAccess::add_printer_via_wizard(app_);

    CHECK(events_ == std::vector<std::string>{"teardown", "rebuild"});
    // Registered after the teardown (which clears it) and before the rebuild (whose wizard
    // is what the callback belongs to).
    CHECK(cancel_callback_at_rebuild_);
    CHECK(invalidations_at_teardown_ == 1);
    CHECK(ApplicationTestAccess::wizard_previous_printer_id(app_) == "alpha");
    CHECK(active_at_teardown_ == cfg_->get_active_printer_id());
    CHECK(active_at_teardown_ != "alpha");
    CHECK(has_printer(active_at_teardown_));
    CHECK_FALSE(ApplicationTestAccess::soft_restart_in_progress(app_));
}
