// tests/unit/test_snapmaker_error_classify.cpp
// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "fault_surface_correlation.h"
#include "firmware_fault_codes.h"
#include "gcode_error_router.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "rpc_error_correlation.h"
#include "snapmaker_exceptions.h"

#include <tuple>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

PrinterDiscovery hardware_with_objects(const std::vector<std::string>& names) {
    PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array();
    for (const auto& n : names) {
        objects.push_back(n);
    }
    hw.parse_objects(objects);
    return hw;
}

PrinterDiscovery coded_firmware() {
    return hardware_with_objects({"exception_manager", "print_task_config"});
}

/// A router on the coded firmware; the printer's hardware is cleared afterwards.
struct RouterFixture : public LVGLUITestFixture {
    RouterFixture() {
        get_printer_state().set_hardware(coded_firmware());
    }
    ~RouterFixture() override {
        get_printer_state().set_hardware(PrinterDiscovery{});
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
    helix::ui::RecoveryModalPresenter presenter{nullptr};
    helix::GcodeErrorRouter router{nullptr, nullptr, presenter};
};

} // namespace

TEST_CASE("a coded fault line classifies only where the firmware reports codes",
          "[snapmaker][classify]") {
    const PrinterDiscovery coded = coded_firmware();
    // The capability gates this, not the vendor name.
    const PrinterDiscovery plain = hardware_with_objects({"bed_mesh", "quad_gantry_level"});
    CHECK_FALSE(faultcodes::firmware_reports_fault_codes(plain));
    constexpr const char* kPlate = "!! 0003-0530-0000-0011 The plate has not been removed";
    struct Row {
        const PrinterDiscovery& hw;
        const char* line;
        const char* detail; // nullptr: not classified
    };
    const Row rows[] = {
        {coded, kPlate, "Remove the PEI sheet"},
        // No wording of ours: the firmware's own text.
        {coded, "!! 0002-0999-0000-0007 something we have no wording for",
         "something we have no wording for"},
        {coded, "!! Must home Z axis first", nullptr},
        {plain, kPlate, nullptr},
    };
    for (const Row& r : rows) {
        CAPTURE(r.line);
        const auto e = faultcodes::classify(r.hw, r.line);
        REQUIRE(e.has_value() == (r.detail != nullptr));
        if (e) {
            CHECK(e->detail.find(r.detail) != std::string::npos);
            CHECK(e->source == ErrorSource::SNAPMAKER);
        }
    }

    // A mains loss arrives through invoke_shutdown with the code in a JSON "coded"
    // field, anywhere in the line.
    const auto loss =
        faultcodes::classify(coded, R"(error: {"coded": "0003-0522-0000-0017", )"
                                    R"("msg":"mcu: Power loss triggered", "oneshot": 0})");
    REQUIRE(loss.has_value());
    CHECK(loss->code == "0003-0522-0000-0017");
    CHECK(loss->detail.find("Power was lost") != std::string::npos);
    CHECK(loss->severity == ErrorSeverity::CRITICAL);
}

TEST_CASE_METHOD(RouterFixture, "the router decodes an unknown coded fault's envelope",
                 "[snapmaker][classify][firmware_error_envelope]") {
    // An unknown code keeps the firmware's text, which on this firmware is a
    // JSON envelope; the user must get its msg, not the raw object.
    REQUIRE_NOTHROW(GcodeErrorRouterTestAccess::process_line(
        router,
        R"(!! {"coded": "0002-0999-0000-0007", "oneshot": 0, "msg":"no wording for this"})"));
    drain();

    REQUIRE(fault_surface_correlation::was_recently_surfaced("no wording for this"));
}

// Translation: the fault table holds the English source; the wording becomes
// user-facing at the detail/message assignment, which is where lv_tr() lives.

#include "translation_loader.h"

// Standing faults: the exception_manager list reaches the screen through the
// same classify -> wording -> presentation path a console line takes.

namespace {

nlohmann::json standing_frame(std::vector<nlohmann::json> entries) {
    return {{"exception_manager", {{"exceptions", std::move(entries)}}}};
}

nlohmann::json power_loss_entry() {
    // The payload the hardware raises for a mains loss during a print: level 1.
    return {{"id", 522},
            {"index", 0},
            {"code", 17},
            {"level", 1},
            {"message", "exception id:522 index:0 code:17 power loss"},
            {"is_persistent", 0}};
}

/// The notification shape register_notify_update delivers: params[0] is the
/// status delta, params[1] the eventtime.
nlohmann::json notify_frame(const nlohmann::json& status) {
    return {{"method", "notify_status_update"}, {"params", nlohmann::json::array({status, 0.0})}};
}

} // namespace

TEST_CASE("read_standing_faults tells silent apart from empty", "[snapmaker][standing]") {
    const PrinterDiscovery hw = coded_firmware();

    // A delta frame that omits the fault object says nothing about faults.
    nlohmann::json delta = nlohmann::json::object();
    delta["toolhead"] = {{"homed_axes", "xyz"}};
    REQUIRE_FALSE(faultcodes::read_standing_faults(hw, delta).has_value());

    // An explicit empty list reports that none stand.
    const auto empty = faultcodes::read_standing_faults(hw, standing_frame({}));
    REQUIRE(empty.has_value());
    REQUIRE(empty->empty());

    // A printer without the capability never speaks for the frame either.
    const PrinterDiscovery plain = hardware_with_objects({"bed_mesh", "quad_gantry_level"});
    REQUIRE_FALSE(
        faultcodes::read_standing_faults(plain, standing_frame({power_loss_entry()})).has_value());
}

TEST_CASE("fault_status_subset keeps only fault objects", "[snapmaker][standing]") {
    nlohmann::json frame = standing_frame({power_loss_entry()});
    frame["toolhead"] = {{"homed_axes", "xyz"}};
    const nlohmann::json subset = faultcodes::fault_status_subset(frame);
    REQUIRE(subset.size() == 1);
    REQUIRE(subset == standing_frame({power_loss_entry()}));

    nlohmann::json unrelated;
    unrelated["toolhead"] = {{"homed_axes", "xyz"}};
    REQUIRE(faultcodes::fault_status_subset(unrelated).empty());
    REQUIRE(faultcodes::fault_status_subset(nlohmann::json::array()).empty());
}

TEST_CASE("read_standing_faults emits console-equivalent coded lines", "[snapmaker][standing]") {
    const auto lines =
        faultcodes::read_standing_faults(coded_firmware(), standing_frame({power_loss_entry()}));
    REQUIRE(lines.has_value());
    REQUIRE(lines->size() == 1);
    // The line must parse through the same classify path a console line takes:
    // the `!!` prefix and the four {:04d} groups are that path's contract.
    REQUIRE((*lines)[0] == "!! 0001-0522-0000-0017 exception id:522 index:0 code:17 power loss");
    auto e = faultcodes::classify(coded_firmware(), (*lines)[0]);
    REQUIRE(e.has_value());
    REQUIRE(e->code == "0001-0522-0000-0017");

    // One formatter serves the raise notification too.
    const auto note =
        faultcodes::read_fault_notification("notify_exception_notification", power_loss_entry());
    REQUIRE(note.has_value());
    CHECK(note->line == (*lines)[0]);
    CHECK(note->message == "exception id:522 index:0 code:17 power loss");
}

TEST_CASE_METHOD(RouterFixture, "a standing fault surfaces once until cleared or reconnected",
                 "[snapmaker][standing]") {
    const nlohmann::json raised = notify_frame(standing_frame({power_loss_entry()}));
    const auto feed = [this](const nlohmann::json& msg) {
        GcodeErrorRouterTestAccess::on_notify_status_update(router, msg);
        drain();
    };
    const auto fed = [this] { return GcodeErrorRouterTestAccess::standing_fed_count(router); };
    const auto seen = [this] { return GcodeErrorRouterTestAccess::standing_seen_count(router); };

    // Level 1 alone would classify INFO and surface nothing; a standing fault
    // is current by definition, so the path floors it to a toast.
    feed(raised);
    CHECK(fed() == 1);
    const auto wording =
        snapmaker::exception_message(*snapmaker::decode_exception_code("0001-0522-0000-0017"));
    REQUIRE_FALSE(wording.empty());
    CHECK(fault_surface_correlation::was_recently_surfaced(std::string(wording)));

    feed(raised);
    CHECK(fed() == 1);
    CHECK(seen() == 1);

    // A frame without the fault object says nothing: not "all cleared".
    feed(notify_frame({{"toolhead", {{"homed_axes", "xyz"}}}}));
    CHECK(seen() == 1);
    CHECK(fed() == 1);

    feed(notify_frame(standing_frame({})));
    CHECK(seen() == 0);
    feed(raised);
    CHECK(fed() == 2);
    CHECK(seen() == 1);

    // A fresh connection resets the seen set, so the subscription's first full
    // frame surfaces a fault that survived the disconnect.
    GcodeErrorRouterTestAccess::on_connected(router);
    CHECK(seen() == 0);
    feed(raised);
    CHECK(fed() == 3);
    process_lvgl(250); // the deferred toast frees its context
}

TEST_CASE_METHOD(RouterFixture, "a standing fault renders translated", "[snapmaker][standing]") {
    helix::ui::ensure_translation_loaded("de");
    lv_translation_set_language("de");

    // The render path owns translation: expect exactly what classify produces
    // for the same code under this locale.
    auto expected = faultcodes::classify(get_printer_state().get_discovery(),
                                         "!! 0003-0530-0000-0011 platten nicht entfernt");
    REQUIRE(expected.has_value());
    REQUIRE(expected->detail.find("Entferne die PEI-Platte") != std::string::npos);

    GcodeErrorRouterTestAccess::on_notify_status_update(
        router, notify_frame(standing_frame({{{"id", 530},
                                              {"index", 0},
                                              {"code", 11},
                                              {"level", 3},
                                              {"message", "The plate has not been removed"},
                                              {"is_persistent", 0}}})));
    drain();

    REQUIRE(GcodeErrorRouterTestAccess::standing_fed_count(router) == 1);
    REQUIRE(fault_surface_correlation::was_recently_surfaced(expected->detail));

    lv_translation_set_language(helix::ui::kIdentityLocale);
}

// Raise notifications: the firmware pushes every raise on a websocket method
// the provider table names, and the coded copy must win over the console
// prose of the same fault.

namespace {

/// The oneshot the hardware raises for SET_PRINT_PREFERENCES during a print.
nlohmann::json prefs_entry() {
    return {{"id", 531},
            {"index", 0},
            {"code", 16},
            {"level", 1},
            {"message", "[print_task_config] not allow to set preferences during printing!"},
            {"is_persistent", 0}};
}

/// The frame shape the method callback delivers, method name as measured on a U1.
nlohmann::json raise_frame(const nlohmann::json& entry) {
    return {{"method", "notify_exception_notification"},
            {"params", nlohmann::json::array({entry})}};
}

constexpr const char* kPrefsCode = "0001-0531-0000-0016";
constexpr const char* kPrefsMethod = "notify_exception_notification";
constexpr const char* kPrefsMessage =
    "[print_task_config] not allow to set preferences during printing!";

} // namespace

TEST_CASE_METHOD(RouterFixture, "prose then its coded raise show only our wording",
                 "[snapmaker][fault-notify]") {
    // The console copy first: code-stripped, the generic classifier's to own.
    GcodeErrorRouterTestAccess::process_line(router, std::string("!! ") + kPrefsMessage);
    // The coded raise milliseconds later.
    GcodeErrorRouterTestAccess::on_notify_fault(router, kPrefsMethod, raise_frame(prefs_entry()));
    drain();

    // Both spellings schedule a held presentation; only the coded one fires.
    process_lvgl(250);
    REQUIRE(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 1);
    REQUIRE(GcodeErrorRouterTestAccess::last_deferred_shown(router) == kPrefsCode);
}

TEST_CASE_METHOD(RouterFixture, "a coded raise after the prose fired shows a second toast",
                 "[snapmaker][fault-notify]") {
    GcodeErrorRouterTestAccess::process_line(router, std::string("!! ") + kPrefsMessage);
    drain();
    // Past the 150ms hold the prose has shown; there is nothing pending to
    // stand down anymore.
    process_lvgl(250);
    REQUIRE(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 1);

    // The coded raise then surfaces ours. Accepted rather than suppressed: the
    // two spellings share no recorded identity (prose recorded its cleaned
    // text, the code carries ours), and wording ours over the firmware's
    // chinglish is worth one transient duplicate toast.
    GcodeErrorRouterTestAccess::on_notify_fault(router, kPrefsMethod, raise_frame(prefs_entry()));
    drain();
    process_lvgl(250);
    REQUIRE(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 2);
    REQUIRE(GcodeErrorRouterTestAccess::last_deferred_shown(router) == kPrefsCode);
}

TEST_CASE_METHOD(RouterFixture,
                 "a standing fault and its notification surface once, in either order",
                 "[snapmaker][fault-notify][standing]") {
    const bool notification_first = GENERATE(true, false);
    CAPTURE(notification_first);
    const auto notify = [this] {
        GcodeErrorRouterTestAccess::on_notify_fault(router, kPrefsMethod,
                                                    raise_frame(prefs_entry()));
        drain();
    };
    const auto status = [this] {
        GcodeErrorRouterTestAccess::on_notify_status_update(
            router, notify_frame(standing_frame({prefs_entry()})));
        drain();
    };
    if (notification_first) {
        notify();
        status();
    } else {
        status();
        notify();
    }
    CHECK(GcodeErrorRouterTestAccess::standing_fed_count(router) == 1);

    process_lvgl(250);
    REQUIRE(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 1);
    CHECK(GcodeErrorRouterTestAccess::last_deferred_shown(router) == kPrefsCode);
}

TEST_CASE_METHOD(RouterFixture, "a caller-handled RPC error suppresses the notification",
                 "[snapmaker][fault-notify]") {
    // The RPC response carries the firmware's bare message, which is the
    // notification's identity too, so the pre-check catches it.
    rpc_error_correlation::record_caller_handled(kPrefsMessage);

    GcodeErrorRouterTestAccess::on_notify_fault(router, kPrefsMethod, raise_frame(prefs_entry()));
    drain();
    process_lvgl(250);

    REQUIRE(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 0);
}

TEST_CASE_METHOD(RouterFixture, "a printer without the code channel ignores notifications",
                 "[snapmaker][fault-notify]") {
    get_printer_state().set_hardware(hardware_with_objects({"bed_mesh", "quad_gantry_level"}));
    GcodeErrorRouterTestAccess::on_notify_fault(router, kPrefsMethod, raise_frame(prefs_entry()));
    drain();
    process_lvgl(250);

    REQUIRE(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 0);
    REQUIRE_FALSE(fault_surface_correlation::was_recently_surfaced(kPrefsMessage));
}

// Feed failures: the feeder module's codes carry our cause and fix, never the
// firmware's state dump, and a print they pause waits on a dialog.

#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../test_helpers/toast_log.h"
#include "../ui_test_utils.h"
#include "ams_backend_snapmaker.h"
#include "ams_state.h"
#include "display_wake_request.h"

namespace {

/// The console line a U1 printed when head 0's extruder never gripped (live, 11-20).
constexpr const char* kGripFailLine =
    "!! 0002-0525-0000-0051 extruder[0]: state: load_extruding, error: move_extrude!raw "
    "msg:logic error!";

snapmaker::FaultWording feed_row(int code) {
    auto row = snapmaker::fault_wording({2, snapmaker::kFeedingModuleId, 0, code});
    REQUIRE(row.has_value());
    return *row;
}

ClassifyContext printing_ctx() {
    ClassifyContext ctx;
    ctx.is_printing = true;
    return ctx;
}

bool has_flow(const ErrorEvent& e, const char* flow) {
    return std::any_of(e.recovery_actions.begin(), e.recovery_actions.end(),
                       [flow](const RecoveryAction& a) { return a.guided_flow == flow; });
}

/// The primary way on: its label, the flow it opens and the lane it acts on.
std::tuple<std::string, std::string, int> primary_action(const ErrorEvent& e) {
    for (const auto& a : e.recovery_actions) {
        if (a.style == "primary") {
            return {a.label, a.guided_flow, a.lane};
        }
    }
    return {};
}

} // namespace

TEST_CASE("each feeder code reads its own cause and fix", "[snapmaker][feed_failure]") {
    const auto grip = feed_row(51);
    CHECK(std::string(grip.cause).find("never gripped") != std::string::npos);
    CHECK(std::string(grip.fix).find("Cut the filament end square") != std::string::npos);
    CHECK(std::string(grip.summary) == "{} could not load its filament");

    CHECK(std::string(feed_row(13).cause).find("no filament") != std::string::npos);
    CHECK(std::string(feed_row(35).fix).find("snapped") != std::string::npos);
    CHECK(std::string(feed_row(15).cause).find("already in") != std::string::npos);
    CHECK(std::string(feed_row(70).summary) == "{} could not unload its filament");
    // Codes sharing a remedy share its words.
    CHECK(std::string(feed_row(31).fix) == feed_row(32).fix);
}

TEST_CASE("an unknown feeder code reads as a generic load failure", "[snapmaker][feed_failure]") {
    const auto unknown = feed_row(77);
    CHECK(std::string(unknown.cause) == "Filament could not be fed to this head.");
    CHECK(std::string(unknown.summary) == "{} could not load its filament");
    // An unknown code of another module keeps the firmware's own text.
    CHECK_FALSE(snapmaker::fault_wording({2, 530, 0, 51}).has_value());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a feed failure during a print names the head and blocks with its ways on",
                 "[snapmaker][feed_failure]") {
    get_printer_state().set_hardware(coded_firmware());
    const AmsBackendSnapmaker backend(nullptr, nullptr);
    auto e = backend.classify_error(kGripFailLine, printing_ctx());
    REQUIRE(e.has_value());
    CHECK(e->title == "Toolhead 1 could not load its filament");
    CHECK(e->detail.find("never gripped") != std::string::npos);
    CHECK(e->detail.find("Cut the filament end square") != std::string::npos);
    CHECK(e->detail.find("logic error") == std::string::npos);
    CHECK(e->detail.find("load_extruding") == std::string::npos);
    CHECK(e->severity == ErrorSeverity::CRITICAL);
    // The way on loads the failed head again, in place.
    CHECK(primary_action(*e) ==
          std::tuple<std::string, std::string, int>{"Load", kLoadLaneFlowId, 0});
    CHECK(has_flow(*e, kCancelPrintFlowId));
    CHECK(e->code == "0002-0525-0000-0051");

    auto unload = backend.classify_error("!! 0002-0525-0003-0070 extruder[3]: state: unload_doing",
                                         printing_ctx());
    REQUIRE(unload.has_value());
    CHECK(primary_action(*unload) ==
          std::tuple<std::string, std::string, int>{"Unload", kUnloadLaneFlowId, 3});
    // Filament already in the feed path comes out before anything loads.
    auto blocked =
        backend.classify_error("!! 0002-0525-0001-0015 extruder[1]: state: x", printing_ctx());
    REQUIRE(blocked.has_value());
    CHECK(primary_action(*blocked) ==
          std::tuple<std::string, std::string, int>{"Unload", kUnloadLaneFlowId, 1});
    // A hand feed has no one-tap retry: the Filament panel offers the choices.
    auto hand = backend.classify_error("!! 0002-0525-0002-0090 extruder[2]: state: manual_feed",
                                       printing_ctx());
    REQUIRE(hand.has_value());
    CHECK(has_flow(*hand, kOpenFilamentFlowId));

    auto third = backend.classify_error("!! 0002-0525-0002-0013 extruder[2]: state: load_prepare",
                                        printing_ctx());
    REQUIRE(third.has_value());
    CHECK(third->title == "Toolhead 3 could not preload its filament");

    auto unknown =
        backend.classify_error("!! 0002-0525-0001-0077 extruder[1]: state: x", printing_ctx());
    REQUIRE(unknown.has_value());
    CHECK(unknown->detail.find("Filament could not be fed to this head.") == 0);
    get_printer_state().set_hardware(PrinterDiscovery{});
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a feed failure on an idle machine answers the command as a toast",
                 "[snapmaker][feed_failure]") {
    get_printer_state().set_hardware(coded_firmware());
    const AmsBackendSnapmaker backend(nullptr, nullptr);
    auto e = backend.classify_error(kGripFailLine, ClassifyContext{});
    REQUIRE(e.has_value());
    CHECK(e->severity == ErrorSeverity::WARNING);
    CHECK(e->recovery_actions.empty());
    CHECK(e->command_refusal);
    CHECK(e->detail.find("never gripped") != std::string::npos);
    get_printer_state().set_hardware(PrinterDiscovery{});
}

TEST_CASE_METHOD(LVGLUITestFixture, "a runout names the head instead of the sensor",
                 "[snapmaker][feed_failure]") {
    // The U1 raised this one live as a raw toast: "0002-0523-0000-0000 e0_filament runout".
    get_printer_state().set_hardware(coded_firmware());
    const AmsBackendSnapmaker backend(nullptr, nullptr);
    auto e = backend.classify_error("!! 0002-0523-0000-0000 e0_filament runout", printing_ctx());
    REQUIRE(e.has_value());
    CHECK(e->title == "Toolhead 1 ran out of filament");
    CHECK(e->detail.find("e0_filament") == std::string::npos);
    // The runout guidance owns the dialog; this stays a notice.
    CHECK(e->severity == ErrorSeverity::WARNING);
    CHECK(e->recovery_actions.empty());
    get_printer_state().set_hardware(PrinterDiscovery{});
}

TEST_CASE("the fault table covers runs of codes and leaves message-only codes alone",
          "[snapmaker][feed_failure]") {
    // A run of codes shares a row; every code in the documented map resolves.
    for (int code : {7, 12, 17, 24, 34}) {
        CHECK(snapmaker::fault_wording({2, 523, 1, code}).has_value());
    }
    CHECK(std::string(snapmaker::fault_wording({2, 523, 0, 20})->summary) ==
          "Toolhead change stopped at {}");
    // The codes whose message is the only reason keep the firmware's text.
    CHECK_FALSE(snapmaker::fault_wording({3, 522, 0, 0}).has_value());
    CHECK_FALSE(snapmaker::fault_wording({2, 523, 0, 9000}).has_value());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the live grip failure raises the dialog for head 0, wakes the display, no toast",
                 "[snapmaker][feed_failure]") {
    get_printer_state().set_hardware(coded_firmware());
    get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
    AmsState::instance().set_backend(std::make_unique<AmsBackendSnapmaker>(nullptr, nullptr));
    int wakes = 0;
    set_display_wake_handler([&wakes]() { ++wakes; });
    std::vector<std::string> alerts;
    ui::set_test_notification_error_hook([&alerts](const std::string& m) { alerts.push_back(m); });
    test::ToastLog toasts;

    {
        helix::ui::RecoveryModalPresenter presenter(nullptr);
        helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
        GcodeErrorRouterTestAccess::process_line(router, kGripFailLine);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);

        CHECK(presenter.is_visible());
        CHECK(RecoveryModalPresenterTestAccess::shown_detail(presenter).find("never gripped") !=
              std::string::npos);
        CHECK(wakes == 1);
        CHECK(toasts.shown.empty());
        CHECK(alerts.empty());
        CHECK(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 0);
    }

    ui::set_test_notification_error_hook(nullptr);
    set_display_wake_handler(nullptr);
    AmsState::instance().set_backend(nullptr);
    get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
    get_printer_state().set_hardware(PrinterDiscovery{});
}

// The U1 keeps a runout standing in exception_manager after the print it paused
// is cancelled, and every reconnect replays the list. Idle, the runout belongs
// to no job, and the sensor's own "Filament removed" notice covers a live one.
TEST_CASE_METHOD(LVGLUITestFixture, "a runout left standing after the print ended shows nothing",
                 "[snapmaker][standing][runout_toast]") {
    get_printer_state().set_hardware(coded_firmware());
    get_printer_state().update_from_status({{"print_stats", {{"state", "cancelled"}}}});
    AmsState::instance().set_backend(std::make_unique<AmsBackendSnapmaker>(nullptr, nullptr));
    fault_surface_correlation::clear_for_test();
    std::vector<std::string> titles;
    ui::set_test_notification_event_hook(
        [&titles](const ui::NotificationEvent& e) { titles.push_back(e.title); });
    std::vector<std::string> alerts;
    ui::set_test_notification_error_hook([&alerts](const std::string& m) { alerts.push_back(m); });
    test::ToastLog toasts;
    // The entry exactly as the U1 reported it hours after the cancel.
    const nlohmann::json runout = {
        {"id", 523}, {"index", 0}, {"code", 0}, {"level", 2}, {"message", "e0_filament runout"}};

    {
        helix::ui::RecoveryModalPresenter presenter(nullptr);
        helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
        GcodeErrorRouterTestAccess::on_notify_status_update(router,
                                                            notify_frame(standing_frame({runout})));
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);
        CHECK(GcodeErrorRouterTestAccess::standing_fed_count(router) == 1);

        // The console copy on an idle machine is the same leftover.
        GcodeErrorRouterTestAccess::process_line(router,
                                                 "!! 0002-0523-0000-0000 e0_filament runout");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);

        CHECK(titles.empty());
        CHECK(alerts.empty());
        CHECK(toasts.shown.empty());
        CHECK_FALSE(presenter.is_visible());

        // The same standing runout while the job waits on it still reports, even
        // in Klipper's pause gap: print_stats reads paused before pause_resume does.
        get_printer_state().update_from_status(
            {{"print_stats", {{"state", "paused"}}}, {"pause_resume", {{"is_paused", false}}}});
        GcodeErrorRouterTestAccess::on_connected(router);
        GcodeErrorRouterTestAccess::on_notify_status_update(router,
                                                            notify_frame(standing_frame({runout})));
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);
        REQUIRE(titles.size() == 1);
        CHECK(titles[0] == "Toolhead 1 ran out of filament");
    }

    ui::set_test_notification_error_hook(nullptr);
    ui::set_test_notification_event_hook(nullptr);
    AmsState::instance().set_backend(nullptr);
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", "standby"}}}, {"pause_resume", {{"is_paused", false}}}});
    get_printer_state().set_hardware(PrinterDiscovery{});
}

#include "filament_sensor_manager.h"

// The runout guidance on screen already says a head ran out; its toast would
// cover the dialog's title (#2137).
TEST_CASE_METHOD(LVGLUITestFixture,
                 "the runout toast stands down for the runout dialog of its head",
                 "[snapmaker][feed_failure][runout_toast]") {
    get_printer_state().set_hardware(coded_firmware());
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", "paused"}}}, {"pause_resume", {{"is_paused", true}}}});
    AmsState::instance().set_backend(std::make_unique<AmsBackendSnapmaker>(nullptr, nullptr));
    fault_surface_correlation::clear_for_test();
    std::vector<std::string> titles;
    ui::set_test_notification_event_hook(
        [&titles](const ui::NotificationEvent& e) { titles.push_back(e.title); });
    auto& sensors = FilamentSensorManager::instance();

    {
        helix::ui::RecoveryModalPresenter presenter(nullptr);
        helix::GcodeErrorRouter router(nullptr, nullptr, presenter);

        sensors.set_runout_explained(0);
        GcodeErrorRouterTestAccess::process_line(router,
                                                 "!! 0002-0523-0000-0000 e0_filament runout");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);
        CHECK(titles.empty());

        // A dialog about a sensor with no lane explains no head's runout.
        sensors.set_runout_explained(-1);
        GcodeErrorRouterTestAccess::process_line(router,
                                                 "!! 0002-0523-0000-0000 e0_filament runout");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);
        REQUIRE(titles.size() == 1);
        CHECK(titles[0] == "Toolhead 1 ran out of filament");
        titles.clear();
        fault_surface_correlation::clear_for_test();
        sensors.set_runout_explained(0);

        // Another head's runout is not what the dialog explains.
        GcodeErrorRouterTestAccess::process_line(router,
                                                 "!! 0002-0523-0001-0000 e1_filament runout");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);
        REQUIRE(titles.size() == 1);
        CHECK(titles[0] == "Toolhead 2 ran out of filament");

        // The dialog going up inside the toast's hold still stands it down.
        // Every head's runout shares one detail text: forget head 2's so the
        // duplicate check does not decide this one.
        fault_surface_correlation::clear_for_test();
        sensors.set_runout_explained(std::nullopt);
        GcodeErrorRouterTestAccess::process_line(router,
                                                 "!! 0002-0523-0002-0000 e2_filament runout");
        sensors.set_runout_explained(2);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(250);
        CHECK(titles.size() == 1);
    }

    sensors.set_runout_explained(std::nullopt);
    ui::set_test_notification_event_hook(nullptr);
    AmsState::instance().set_backend(nullptr);
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", "standby"}}}, {"pause_resume", {{"is_paused", false}}}});
    get_printer_state().set_hardware(PrinterDiscovery{});
}
