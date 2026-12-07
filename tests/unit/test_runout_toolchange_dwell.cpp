// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_runout_toolchange_dwell.cpp
 * @brief Telling an AMS tool change apart from a runout.
 *
 * Run with: ./build/bin/helix-tests "[runout][dwell]"
 *
 * A tool change drags filament off the toolhead sensor and feeds the next lane
 * past it. At the sensor edge that is byte-for-byte a runout, so no amount of
 * inspecting the edge can separate them. Only duration can: a swap leaves the
 * sensor clear for tens of seconds and then refills, a runout never refills.
 *
 * So the removal toast serves helix::kRunoutToastDwell before it
 * fires, and a refill inside the dwell cancels it. The dwell is scoped to "a job
 * holds the machine AND an AMS backend is present", because that is the only
 * situation in which a tool change can be the cause.
 *
 * Three things have to hold at once, and the second is the one that makes this
 * worth testing at all:
 *
 *   1. A tool change announces NOTHING - not the removal, and not the insertion
 *      that follows it, since a removal nobody was told about needs no all-clear.
 *   2. A removal that outlasts the dwell IS announced. A suppression that also
 *      swallows the genuine runout has made the printer quieter, not better.
 *   3. Printers the dwell does not cover keep the immediate edge toast.
 *
 * Toasts are observed through the notification hooks in tests/ui_test_utils.h,
 * which see every notification raised whether or not a toast widget is built;
 * the toast stack itself stays empty until ToastManager::init().
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/post_unload_grace_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../ui_test_utils.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_constants.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "test_helpers/backend_harness.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::printer;

namespace {

constexpr const char* kHeadSensor = "filament_switch_sensor head_switch_sensor";

/// Substrings of the two toasts. The full text is prefixed with the role's
/// display name, so match on the invariant half.
constexpr const char* kRemovedWarning = "Filament removed";
constexpr const char* kInsertedInfo = "Filament inserted";

nlohmann::json head_status(bool detected) {
    return nlohmann::json{{kHeadSensor, {{"filament_detected", detected}, {"enabled", true}}}};
}

/// A backend that reports whichever AmsType the test needs, with the traits of the real
/// backend of that type. The dwell asks only "is there a backend, what type, and does it
/// own the runout", so nothing else has to be faithful.
class TypedBackend : public AmsBackendMock {
  public:
    explicit TypedBackend(AmsType type) : AmsBackendMock(4), type_(type) {}

    AmsType get_type() const override {
        return type_;
    }

    [[nodiscard]] BackendTraits traits() const override {
        switch (type_) {
        case AmsType::AD5X_IFS:
            return AmsBackendAd5xIfs::kTraits;
        case AmsType::ACE:
            return AmsBackendAce::kTraits;
        default:
            return {};
        }
    }

  private:
    AmsType type_;
};

/// RAII capture of both toast severities. Severity is kept apart on purpose: the
/// removal is a WARNING and the insertion an INFO, so a suppression that caught
/// the wrong one fails on severity as well as on text.
class ToastCapture {
  public:
    ToastCapture() {
        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings_.push_back(msg); });
        helix::ui::set_test_notification_info_hook(
            [this](const std::string& msg) { infos_.push_back(msg); });
    }

    ~ToastCapture() {
        helix::ui::set_test_notification_warning_hook(nullptr);
        helix::ui::set_test_notification_info_hook(nullptr);
    }

    ToastCapture(const ToastCapture&) = delete;
    ToastCapture& operator=(const ToastCapture&) = delete;

    [[nodiscard]] int warnings_containing(const std::string& needle) const {
        return count(warnings_, needle);
    }

    [[nodiscard]] int infos_containing(const std::string& needle) const {
        return count(infos_, needle);
    }

  private:
    static int count(const std::vector<std::string>& msgs, const std::string& needle) {
        int n = 0;
        for (const auto& m : msgs) {
            if (m.find(needle) != std::string::npos) {
                ++n;
            }
        }
        return n;
    }

    std::vector<std::string> warnings_;
    std::vector<std::string> infos_;
};

/// A real sensor edge on the real manager, mid-print, with a real backend
/// installed. The manager is a process singleton, so the fixture has to start
/// from a known sensor set with the startup grace already expired - otherwise
/// whichever test ran first in the shard decides the answer.
class DwellFixture : public LVGLTestFixture {
  public:
    DwellFixture() {
        get_printer_state().init_subjects(false);
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();

        auto& fsm = FilamentSensorManager::instance();
        fsm.init_subjects();
        PostUnloadGraceTestAccess::reset(fsm);
        fsm.set_master_enabled(true);
        discover_filament_sensors(fsm, {kHeadSensor});
        fsm.set_role(kHeadSensor, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));

        // Filament present, and the startup grace spent, before anything is
        // asserted. discover() re-anchors that grace, so it has to be
        // cleared after the sensors are installed, not before.
        fsm.update_from_status(head_status(true));
        PostUnloadGraceTestAccess::clear_startup_grace(fsm);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE_FALSE(fsm.is_in_startup_grace_period());

        // None of the OTHER suppression terms may be standing, or a green test
        // would prove nothing about the dwell.
        REQUIRE_FALSE(is_wizard_active());
        REQUIRE_FALSE(AmsState::instance().is_filament_operation_active());
        REQUIRE_FALSE(AmsState::instance().post_unload_runout_grace_armed());
    }

    ~DwellFixture() override {
        AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Install a backend and start a print: both halves of the dwell's scope.
    static void printing_with(AmsType type) {
        AmsState::instance().add_backend(std::make_unique<TypedBackend>(type));
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    }

    static void sensor(bool detected) {
        FilamentSensorManager::instance().update_from_status(head_status(detected));
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A status payload carrying no sensor key, which is what Moonraker sends
    /// most of the time. The dwell is swept on every payload, so this is how a
    /// dwell that has come due gets noticed.
    static void tick() {
        FilamentSensorManager::instance().update_from_status(nlohmann::json::object());
        helix::ui::UpdateQueue::instance().drain();
    }

    static void age_past_dwell() {
        PostUnloadGraceTestAccess::age_removal_dwell(
            FilamentSensorManager::instance(), helix::kRunoutToastDwell + std::chrono::seconds(1));
    }
};

} // namespace

TEST_CASE_METHOD(DwellFixture, "A tool change inside the dwell announces nothing at all",
                 "[runout][dwell][sensors]") {
    printing_with(AmsType::AD5X_IFS);

    ToastCapture toasts;

    // The swap pulls filament off the head sensor...
    sensor(false);
    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
    CHECK(PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));

    // ...and the next lane arrives before the dwell is up.
    sensor(true);

    // Neither half is news. The insertion is suppressed too: an all-clear for a
    // removal nobody was told about is its own false alarm.
    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
    CHECK(toasts.infos_containing(kInsertedInfo) == 0);
    CHECK_FALSE(
        PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));

    // And the dwell is spent, not merely quiet - a later tick cannot resurrect it.
    age_past_dwell();
    tick();
    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
}

TEST_CASE_METHOD(DwellFixture, "A removal that outlasts the dwell is announced once",
                 "[runout][dwell][sensors]") {
    printing_with(AmsType::AD5X_IFS);

    ToastCapture toasts;
    sensor(false);
    REQUIRE(toasts.warnings_containing(kRemovedWarning) == 0);

    // Filament never comes back. This is the event the toast exists to report,
    // and it has to survive the suppression that quiets the tool change.
    age_past_dwell();
    tick();
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);

    // Exactly once. The record is erased as it fires, so further payloads - of
    // which a print sends many - must not repeat it.
    tick();
    tick();
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

TEST_CASE_METHOD(DwellFixture, "With no AMS backend the removal toast still fires on the edge",
                 "[runout][dwell][sensors]") {
    // A printer with no AMS has no tool change to confuse a runout with, so it
    // keeps the immediate warning. This is what scopes the dwell rather than
    // letting it slow every printer down.
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(AmsState::instance().get_backend() == nullptr);

    ToastCapture toasts;
    sensor(false);

    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
    CHECK_FALSE(
        PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));
}

TEST_CASE_METHOD(DwellFixture,
                 "With no job holding the machine the removal toast fires on the edge",
                 "[runout][dwell][sensors]") {
    // Idle, so a tool change is not what emptied the sensor. ACE rather than
    // AD5X because AD5X has its own idle auto-unload suppression, which would
    // make this pass for the wrong reason.
    AmsState::instance().add_backend(std::make_unique<TypedBackend>(AmsType::ACE));
    helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));

    ToastCapture toasts;
    sensor(false);

    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

TEST_CASE_METHOD(DwellFixture, "A dwell outstanding when the job ends is dropped, not deferred",
                 "[runout][dwell][sensors]") {
    printing_with(AmsType::AD5X_IFS);

    ToastCapture toasts;
    sensor(false);
    REQUIRE(PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));

    // The print ends with the sensor still clear. Whatever the head sensor does
    // between prints belongs to the idle-side suppressions - firing a mid-print
    // runout warning after the job is over would be a fresh false alarm, one
    // the dwell itself introduced.
    helix::test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    helix::ui::UpdateQueue::instance().drain();
    age_past_dwell();
    tick();

    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
    CHECK_FALSE(
        PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));
}

TEST_CASE_METHOD(DwellFixture, "A runout that stops the print is still announced",
                 "[runout][dwell][sensors]") {
    printing_with(AmsType::AD5X_IFS);

    ToastCapture toasts;
    sensor(false);
    REQUIRE(toasts.warnings_containing(kRemovedWarning) == 0);

    // Klipper's runout_gcode cancels rather than pauses on plenty of printers,
    // and a user faced with a runout-paused print often cancels it well inside
    // the dwell. Either way the job ends with this sensor still empty, which is
    // the runout itself - and on a backend that raises no fault of its own the
    // toast is the only account of it the user gets.
    helix::test::set_wire_state(get_printer_state(), PrintJobState::CANCELLED);
    helix::ui::UpdateQueue::instance().drain();
    age_past_dwell();
    tick();

    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

TEST_CASE_METHOD(DwellFixture, "A dwell coming due mid filament operation stays quiet",
                 "[runout][dwell][sensors]") {
    printing_with(AmsType::AD5X_IFS);

    ToastCapture toasts;
    sensor(false);
    REQUIRE(PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));

    // Recovering from a runout means loading filament, and a load drags it past
    // this sensor. The same term that silences the edge during an AMS operation
    // has to hold at expiry, or the warning lands in the middle of the reload
    // the user started to fix it.
    AmsState::instance().set_action(AmsAction::LOADING);
    REQUIRE(AmsState::instance().is_filament_operation_active());
    age_past_dwell();
    tick();

    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
    AmsState::instance().set_action(AmsAction::IDLE);
}

namespace {
nlohmann::json zmod_change(int channel) {
    return nlohmann::json{
        {"gcode_macro END_CHANGE_FILAMENT", {{"last_data", {{"channel", channel}}}}}};
}
} // namespace

// Z-Mod on the AD5X handles a runout itself: the head sensor pauses the print,
// ANALOG_PRUTOK finds a spool of the same colour and material, feeds it through
// _A_CHANGE_FILAMENT and resumes. None of that is an op of ours, so the backend
// reads the change from the macro's last_data.channel.
TEST_CASE_METHOD(DwellFixture, "A Z-Mod runout auto-swap longer than the dwell announces nothing",
                 "[runout][dwell][sensors][1714]") {
    auto owned = std::make_unique<helix::test::WiredBackend<helix::AmsBackendAd5xIfs>>();
    auto* backend = owned.get();
    AmsState::instance().add_backend(std::move(owned));
    REQUIRE(backend->start().success());
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    ToastCapture toasts;
    sensor(false);
    REQUIRE(PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));

    backend->fire_status(zmod_change(0));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(AmsState::instance().is_filament_operation_active());

    // The swap outlasts the dwell: the unload, the load and the wait for
    // temperature easily do.
    age_past_dwell();
    tick();
    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);

    // The new spool reaches the head, then the change ends.
    sensor(true);
    backend->fire_status(zmod_change(99));
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(AmsState::instance().is_filament_operation_active());
    tick();

    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
    CHECK(toasts.infos_containing(kInsertedInfo) == 0);
}

TEST_CASE_METHOD(DwellFixture, "Z-Mod idle between changes: a runout past the dwell is announced",
                 "[runout][dwell][sensors][1714]") {
    auto owned = std::make_unique<helix::test::WiredBackend<helix::AmsBackendAd5xIfs>>();
    auto* backend = owned.get();
    AmsState::instance().add_backend(std::move(owned));
    REQUIRE(backend->start().success());
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    // The macro is present but idle: no spool matched, so no change started.
    backend->fire_status(zmod_change(99));
    helix::ui::UpdateQueue::instance().drain();

    ToastCapture toasts;
    sensor(false);
    age_past_dwell();
    tick();
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

namespace {

/// A runout dialog on screen for @p lane for the scope's lifetime, as
/// FilamentRunoutHandler states it while its guidance is up.
class RunoutExplained {
  public:
    explicit RunoutExplained(int lane) {
        FilamentSensorManager::instance().set_runout_explained(lane);
    }
    ~RunoutExplained() {
        FilamentSensorManager::instance().set_runout_explained(std::nullopt);
    }
    RunoutExplained(const RunoutExplained&) = delete;
    RunoutExplained& operator=(const RunoutExplained&) = delete;
};

} // namespace

// The U1 run (#2137): the guidance went up at the pause, and the dwell that
// opened on the same sensor came due 45 s later, drawing its warning over the
// dialog's title.
TEST_CASE_METHOD(DwellFixture,
                 "A removal the runout dialog explains is not announced after the dwell",
                 "[runout][dwell][sensors][runout_toast]") {
    printing_with(AmsType::AD5X_IFS);

    ToastCapture toasts;
    sensor(false);
    {
        // The head sensor names no lane, which is what the dialog reports for it.
        RunoutExplained dialog(-1);
        age_past_dwell();
        tick();
        CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
        CHECK_FALSE(
            PostUnloadGraceTestAccess::removal_dwell_pending(FilamentSensorManager::instance()));
    }

    // Closed, the next removal is news again.
    sensor(true);
    sensor(false);
    age_past_dwell();
    tick();
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

TEST_CASE_METHOD(DwellFixture, "A removal the runout dialog explains is not announced on the edge",
                 "[runout][dwell][sensors][runout_toast]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(AmsState::instance().get_backend() == nullptr);

    ToastCapture toasts;
    {
        RunoutExplained dialog(-1);
        sensor(false);
        CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
        // A spool going in is still news under the dialog.
        sensor(true);
        CHECK(toasts.infos_containing(kInsertedInfo) == 1);
    }
    sensor(false);
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

TEST_CASE_METHOD(DwellFixture, "A dialog about another lane leaves a sensor's removal toast alone",
                 "[runout][dwell][sensors][runout_toast]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    ToastCapture toasts;
    RunoutExplained dialog(2);
    CHECK(FilamentSensorManager::instance().runout_explained(2));
    CHECK_FALSE(FilamentSensorManager::instance().runout_explained(1));
    sensor(false);
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}

// A dialog about a sensor that maps to no lane says nothing about a sensor on
// a lane: a toolhead sensor in front of a multi-lane unit beside the unit's
// own lane sensors.
TEST_CASE_METHOD(DwellFixture,
                 "A dialog about a lane-less sensor leaves a lane's removal toast alone",
                 "[runout][dwell][sensors][runout_toast]") {
    constexpr const char* kLaneSensor = "filament_switch_sensor e2_filament";
    auto& fsm = FilamentSensorManager::instance();
    discover_filament_sensors(fsm, {kHeadSensor, kLaneSensor});
    fsm.set_role(kHeadSensor, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
    fsm.set_role(kLaneSensor, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
    const auto lane_status = [&](bool detected) {
        fsm.update_from_status(
            nlohmann::json{{kLaneSensor, {{"filament_detected", detected}, {"enabled", true}}}});
        helix::ui::UpdateQueue::instance().drain();
    };
    sensor(true);
    lane_status(true);
    PostUnloadGraceTestAccess::clear_startup_grace(fsm);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    ToastCapture toasts;
    RunoutExplained dialog(-1);
    CHECK(fsm.runout_explained(-1));
    CHECK_FALSE(fsm.runout_explained(2));
    sensor(false);
    CHECK(toasts.warnings_containing(kRemovedWarning) == 0);
    lane_status(false);
    CHECK(toasts.warnings_containing(kRemovedWarning) == 1);
}
