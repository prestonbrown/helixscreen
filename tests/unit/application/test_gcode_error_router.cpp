// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_notification.h"

#include "../../fake_moonraker_client.h"
#include "../../lvgl_ui_test_fixture.h"
#include "../../test_helpers/gcode_error_router_test_access.h"
#include "../../test_helpers/print_state_test_drivers.h"
#include "../../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "error_classify.h"
#include "fault_surface_correlation.h"
#include "gcode_error_router.h"
#include "helix_test_fixture.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"

#include <string>
#include <utility>
#include <vector>

#include "../../catch_amalgamated.hpp"

using helix::GcodeErrorRouter;

namespace {
struct GcodeErrorRouterTest : public HelixTestFixture {};
} // namespace

TEST_CASE_METHOD(GcodeErrorRouterTest, "clean_error_text turns raw Klipper text into what is shown",
                 "[gcode_error_router][firmware_error_envelope][1387]") {
    // A table hit replaces the whole text with the curated wording; an envelope the table
    // does not know keeps its own msg in the surrounding prose. Only an error-table code
    // indexes the table: a dashed "coded" value never does.
    struct Row {
        const char* raw;
        const char* code;
        const char* contains; ///< nullptr: the text stays as it was
        const char* absent;
    };
    const Row rows[] = {
        {R"({"code":"key849","msg":"retrude error, failed to exit connections","values":[1,"A"]})",
         "key849", "unit 1 slot A", "{"},
        // The table text for key843 asserts one cause; the firmware's msg carries the real one.
        {R"({"code":"key843","msg":"read rfid failed, box is busy","values":[1,"B"]})", "key843",
         "box is busy", "Can't read filament RFID tag"},
        {R"(Internal error during connect: !{"code":"key298","msg":"Can not update MCU rpi config as it is shutdown","values":["rpi"]}
//
// Once the underlying issue is corrected, use the "RESTART"
// command to reload the config and restart the host software.)",
         "key298", "MCU bridge daemon is shut down.", "Once the underlying"},
        {R"(Internal error during connect: !{"code":"key77777","msg":"Bridge gone"}
Once the underlying issue is corrected.)",
         "key77777",
         "Internal error during connect: Bridge gone\nOnce the underlying issue is corrected.",
         "{"},
        {R"(Internal error: {"code":"key77777","values":[1]} tail)", "key77777", nullptr, nullptr},
        {R"({ "code" : "key9001", "msg" : "MCU 'mcu' shutdown" })", "key9001", "MCU 'mcu' shutdown",
         "{"},
        {R"({"coded":"key298","msg":"firmware wording"})", "key298", "firmware wording", "bridge"},
        {"Generic Klipper error with no code marker", "", nullptr, nullptr},
        {R"(Internal error: {"code":"key298, "msg":"broken"})", "", nullptr, nullptr},
        // Klipper's prose is worded by the console classifier, not here.
        {"Must home axis first", "", nullptr, nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.raw);
        std::string text = r.raw;
        std::string code;
        GcodeErrorRouter::clean_error_text(text, code);
        CHECK(code == r.code);
        if (r.contains) {
            CHECK(text.find(r.contains) != std::string::npos);
            CHECK(text.find(r.absent) == std::string::npos);
        } else {
            CHECK(text == r.raw);
        }
    }

    std::string text =
        R"({"coded": "0003-0522-0002-0008", "oneshot": 0, "msg":"Lost communication with MCU 'e0'"})"
        "\nOnce the underlying issue is corrected, use the\nPrinter is shutdown\n";
    std::string code;
    helix::FirmwareCodeScheme scheme = helix::FirmwareCodeScheme::ErrorTable;
    GcodeErrorRouter::clean_error_text(text, code, &scheme);
    CHECK(code == "0003-0522-0002-0008");
    CHECK(scheme == helix::FirmwareCodeScheme::Opaque);
    CHECK(text.rfind("Lost communication with MCU 'e0'\nOnce the underlying issue", 0) == 0);
    CHECK(text.find("Printer is shutdown") != std::string::npos);

    helix::ClassifyContext ctx;
    const auto e = helix::error_classify::classify("!! Must home axis first", ctx);
    REQUIRE(e.has_value());
    CHECK_FALSE(e->title.empty());
    CHECK(e->detail != "Must home axis first");
    CHECK(e->raw_detail == "Must home axis first"); // the dedup identity stays Klipper's line
}

// Replay age gate (#991): the last latched `!!` is replayed on (re)connect.

TEST_CASE_METHOD(GcodeErrorRouterTest, "should_surface_replay shows only a fresh stored error",
                 "[gcode_error_router]") {
    // Unknown age (no stamp) or a stamp slightly in the future (clock skew) still surfaces:
    // a fresh error must never be swallowed on missing data.
    const double now = 1'000'000.0;
    const std::pair<double, bool> rows[] = {
        {now - 5.0, true}, {now - 30.0, true}, {now - 30.001, false}, {now - 287.0, false},
        {0.0, true},       {-1.0, true},       {now + 10.0, true},
    };
    for (const auto& [stamp, surfaces] : rows) {
        CAPTURE(now - stamp);
        CHECK(GcodeErrorRouter::should_surface_replay(stamp, now) == surfaces);
    }
}

TEST_CASE("truncate_for_toast keeps a message within the bound and cuts on a codepoint",
          "[gcode_error_router][errors][toast_cap]") {
    constexpr size_t kMax = GcodeErrorRouter::kToastTextMaxBytes;
    const std::string fits(kMax, 'a');
    CHECK(GcodeErrorRouter::truncate_for_toast(fits) == fits);

    const std::string cut = GcodeErrorRouter::truncate_for_toast(std::string(kMax + 1, 'a'));
    CHECK(cut == std::string(kMax - 3, 'a') + "...");

    // Two-byte "é" and three-byte "混" runs whose plain byte cut lands mid-codepoint.
    for (const auto& [lead, glyph] : {std::pair<std::string, std::string>{"", "é"},
                                      std::pair<std::string, std::string>{"x", "混"}}) {
        std::string text = lead;
        while (text.size() <= kMax) {
            text += glyph;
        }
        const std::string out = GcodeErrorRouter::truncate_for_toast(text);
        INFO("glyph " << glyph << " -> " << out.size() << " bytes");
        REQUIRE(out.size() <= kMax);
        REQUIRE(out.size() >= kMax - 3 - glyph.size() + 1);
        REQUIRE(out.substr(out.size() - 3) == "...");
        const std::string kept = out.substr(0, out.size() - 3);
        CHECK(kept.compare(0, lead.size(), lead) == 0);
        CHECK((kept.size() - lead.size()) % glyph.size() == 0);
    }
}

namespace {

/// A router as the app wires it, over a printer whose discovery a case sets,
/// with every notification the router raises recorded.
class RouterSurfaceFixture : public LVGLUITestFixture {
  public:
    RouterSurfaceFixture() {
        helix::fault_surface_correlation::clear_for_test();
        helix::ui::set_test_notification_event_hook(
            [this](const helix::ui::NotificationEvent& e) { events.push_back(e); });
    }
    ~RouterSurfaceFixture() override {
        helix::ui::set_test_notification_event_hook(nullptr);
        helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::STANDBY);
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
        helix::ui::UpdateQueue::instance().drain();
        helix::fault_surface_correlation::clear_for_test();
    }

    static helix::PrinterDiscovery qidi_box_printer() {
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array(
            {"box_extras", "box_stepper slot0", "box_stepper slot1", "extruder", "heater_bed"}));
        return hw;
    }

    std::vector<helix::ui::NotificationEvent> errors() const {
        std::vector<helix::ui::NotificationEvent> out;
        for (const auto& e : events) {
            if (e.severity == ToastSeverity::ERROR) {
                out.push_back(e);
            }
        }
        return out;
    }

    std::vector<helix::ui::NotificationEvent> events;
};

} // namespace

TEST_CASE_METHOD(RouterSurfaceFixture, "a QIDI fault raised mid-print blocks at once",
                 "[gcode_error_router][qidi]") {
    // QIDI sends no code-stripped prose copy of its coded faults, so nothing is worth
    // waiting for: the blocking alert, not a held toast.
    get_printer_state().set_hardware(qidi_box_printer());
    helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    helix::ui::RecoveryModalPresenter presenter(nullptr);
    GcodeErrorRouter router(nullptr, nullptr, presenter);
    struct Row {
        const char* line;
        const char* title_contains;
    };
    const Row rows[] = {
        {"!!Code:QDE_004_005; Message:Please load the filament to 1B first.", "Slot 2"},
        {"!! Move out of range: 300.000 0.000 10.000 [0.000]", ""},
    };
    for (const auto& r : rows) {
        INFO(r.line);
        events.clear();
        GcodeErrorRouterTestAccess::process_line(router, r.line);
        helix::ui::UpdateQueue::instance().drain();

        REQUIRE(errors().size() == 1);
        CHECK(errors()[0].title.find(r.title_contains) != std::string::npos);
        process_lvgl(250);
        CHECK(events.size() == 1);
        CHECK(GcodeErrorRouterTestAccess::deferred_shown_count(router) == 0);
    }
}

TEST_CASE_METHOD(RouterSurfaceFixture, "a replayed fault reads with the wording a live one gets",
                 "[gcode_error_router][replay]") {
    helix::test::FakeMoonrakerClient client;
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    GcodeErrorRouter router(nullptr, &client, presenter);
    GcodeErrorRouterTestAccess::on_connected(router);
    REQUIRE(client.last_gcode_store_cb);

    client.last_gcode_store_cb({{"!! Must home axis first: 0.000 0.000 0.000 [0.000]",
                                 helix::wall_now_s() - 5, "response"}});
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(errors().size() == 1);
    CHECK(errors()[0].title == "The printer needs homing first");
    CHECK(errors()[0].message.find("A move was sent before the axes were homed") !=
          std::string::npos);
}
