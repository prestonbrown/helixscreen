// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_runout_surface_earned.cpp
 * @brief A backend that raises its own runout fault owns the runout surface only
 *        once that fault is on screen.
 *
 * Run with: ./build/bin/helix-tests "[runout_guidance][earned]"
 *
 * A backend declaring raises_runout_fault_during_job keeps HelixScreen's runout
 * guidance off a paused print, because its own fault dialog says the same thing
 * with better buttons. When that dialog never comes (a firmware PAUSE macro that
 * errors before the box's runout handler runs), the print sits paused with
 * nothing on screen. The guidance therefore waits out a grace from the pause and
 * shows unless a fault dialog appeared in it.
 */

#include "ui_filament_runout_handler.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/post_unload_grace_test_access.h"
#include "../test_helpers/trait_probe_backend.h"
#include "ams_fault_event.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "runout_surface_ownership.h"
#include "runtime_config.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::FilamentSensorManager;
using helix::FilamentSensorRole;
using helix::ui::FilamentRunoutHandler;

namespace {

constexpr const char* kRunoutSensor = "filament_switch_sensor runout_sensor";

nlohmann::json sensor_status(bool detected) {
    return nlohmann::json{{kRunoutSensor, {{"filament_detected", detected}, {"enabled", true}}}};
}

helix::BackendTraits owning_traits(bool during_job) {
    helix::BackendTraits t;
    t.raises_runout_fault = true;
    t.raises_runout_fault_during_job = during_job;
    return t;
}

class EarnedRunoutSurfaceFixture : public LVGLUITestFixture {
  public:
    EarnedRunoutSurfaceFixture() {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        auto& fsm = FilamentSensorManager::instance();
        helix::PostUnloadGraceTestAccess::reset(fsm);
        fsm.set_master_enabled(true);
        discover_filament_sensors(fsm, {kRunoutSensor});
        fsm.set_role(kRunoutSensor, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
        fsm.update_from_status(sensor_status(true));
        helix::PostUnloadGraceTestAccess::clear_startup_grace(fsm);
        helix::runout_ownership::clear_for_test();
        settle();
        presenter = std::make_unique<helix::ui::RecoveryModalPresenter>(api());
        handler = std::make_unique<FilamentRunoutHandler>(api());
    }

    ~EarnedRunoutSurfaceFixture() override {
        handler->hide_modal();
        handler.reset();
        presenter->dismiss();
        presenter.reset();
        settle();
        helix::PostUnloadGraceTestAccess::reset(FilamentSensorManager::instance());
        helix::AmsState::instance().clear_backends();
        helix::runout_ownership::clear_for_test();
    }

    void install(const helix::BackendTraits& traits) {
        auto& ams = helix::AmsState::instance();
        ams.set_backend(std::make_unique<helix::test::TraitProbeBackend>(traits));
        ams.sync_from_backend();
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    /// The print stops on a runout: the toolhead sensor reads empty and
    /// print_stats reports the pause, as the printer sends them.
    void runout_pause() {
        FilamentSensorManager::instance().update_from_status(sensor_status(false));
        get_printer_state().update_from_status(
            nlohmann::json{{"print_stats", {{"state", "paused"}}}});
        handler->on_print_state_changed(::PrintState::Printing, ::PrintState::Paused);
        settle();
    }

    /// The backend's runout fault, through the dialog every backend fault uses.
    void backend_fault_dialog() {
        presenter->present(helix::make_ams_fault_event(
            helix::ErrorSource::CFS, "Filament runout",
            "Filament ran out. Auto-Refill is off. Load filament, then resume.", {}));
        settle();
    }

    std::unique_ptr<helix::ui::RecoveryModalPresenter> presenter;
    std::unique_ptr<FilamentRunoutHandler> handler;
};

constexpr int kGraceMs = static_cast<int>(helix::runout_ownership::kBackendFaultGraceMs);

} // namespace

TEST_CASE_METHOD(EarnedRunoutSurfaceFixture,
                 "a runout pause with no backend fault shows the guidance once the grace passes",
                 "[runout_guidance][earned]") {
    install(owning_traits(/*during_job=*/true));
    REQUIRE_FALSE(get_runtime_config()->should_show_runout_modal());

    runout_pause();
    REQUIRE(FilamentSensorManager::instance().has_real_runout());
    CHECK_FALSE(handler->is_modal_visible());

    process_lvgl(kGraceMs - 1000);
    CHECK_FALSE(handler->is_modal_visible());

    process_lvgl(2000);
    CHECK(handler->is_modal_visible());
    CHECK(handler->is_modal_shown_for_pause());
}

TEST_CASE_METHOD(EarnedRunoutSurfaceFixture,
                 "a backend fault dialog in the grace keeps the guidance away",
                 "[runout_guidance][earned]") {
    install(owning_traits(/*during_job=*/true));

    runout_pause();
    process_lvgl(1000);
    backend_fault_dialog();
    REQUIRE(presenter->is_visible());

    process_lvgl(kGraceMs * 3);
    CHECK_FALSE(handler->is_modal_visible());
}

TEST_CASE_METHOD(EarnedRunoutSurfaceFixture,
                 "a fault dialog from before the pause does not stand for this runout",
                 "[runout_guidance][earned]") {
    install(owning_traits(/*during_job=*/true));
    backend_fault_dialog();
    presenter->dismiss();
    process_lvgl(1000);

    runout_pause();
    process_lvgl(kGraceMs + 1000);
    CHECK(handler->is_modal_visible());
}

TEST_CASE_METHOD(EarnedRunoutSurfaceFixture,
                 "a backend about to swap to its endless-spool backup keeps the guidance away",
                 "[runout_guidance][earned]") {
    auto backend = std::make_unique<helix::test::TraitProbeBackend>(owning_traits(true));
    backend->set_endless_spool_supported(true);
    backend->set_endless_spool_editable(true);
    REQUIRE(backend->set_endless_spool_backup(0, 1) == helix::AmsError{});
    REQUIRE(backend->runout_backup_for(0) == 1);
    auto& ams = helix::AmsState::instance();
    ams.set_backend(std::move(backend));
    ams.sync_from_backend();
    settle();

    runout_pause();
    process_lvgl(kGraceMs * 3);
    CHECK_FALSE(handler->is_modal_visible());
}

TEST_CASE_METHOD(EarnedRunoutSurfaceFixture,
                 "a backend whose fault comes after the sensor keeps the runout surface",
                 "[runout_guidance][earned]") {
    install(owning_traits(/*during_job=*/false));

    runout_pause();
    process_lvgl(kGraceMs * 3);
    CHECK_FALSE(handler->is_modal_visible());
}
