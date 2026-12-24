// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_crash_report_modal.h"
#include "ui_info_qr_modal.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_overlay_qr_scanner.h"
#include "ui_screws_tilt_share_overlay.h"
#include "ui_wifi_setup_hint.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/scoped_env.h"
#include "calibration_types.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/src/widgets/qrcode/lv_qrcode_private.h"
#include "qr_decoder.h"
#include "screws_tilt_share_text.h"
#include "snapshot_qr_scanner.h"
#include "spoolman_types.h"
#include "system/crash_reporter.h"

#include <array>
#include <filesystem>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using helix::QrDecoder;
using namespace helix;
using helix::ui::get_qr_scanner_overlay;

// The modals that show a QR code: the payload read off the lv_qrcode widget itself, so the
// cases hold however the frame around the code is built.

namespace {

void collect_qrcodes(lv_obj_t* obj, std::vector<lv_obj_t*>& out) {
    if (lv_obj_check_type(obj, &lv_qrcode_class)) {
        out.push_back(obj);
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        collect_qrcodes(lv_obj_get_child(obj, i), out);
    }
}

/// The dialog's only QR code; fails the case when there is none or several.
lv_obj_t* only_qrcode(lv_obj_t* dialog) {
    std::vector<lv_obj_t*> found;
    collect_qrcodes(dialog, found);
    REQUIRE(found.size() == 1);
    return found.front();
}

size_t qrcode_count(lv_obj_t* dialog) {
    std::vector<lv_obj_t*> found;
    collect_qrcodes(dialog, found);
    return found.size();
}

/// No object between the code and the dialog is hidden.
bool shown_within(lv_obj_t* obj, lv_obj_t* dialog) {
    for (lv_obj_t* o = obj; o && o != dialog; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o)) {
            return false;
        }
    }
    return true;
}

std::string payload(lv_obj_t* qr) {
    auto* q = reinterpret_cast<lv_qrcode_t*>(qr);
    return std::string(reinterpret_cast<const char*>(q->data), q->data_len);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ScrewsTiltShareOverlay draws the share text as a QR",
                 "[qr_modal][screws_tilt]") {
    std::vector<ScrewTiltResult> results(2);
    results[0].screw_name = "front_left";
    results[0].z_height = 2.5f;
    results[0].is_reference = true;
    results[1].screw_name = "front_right";
    results[1].z_height = 2.45f;
    results[1].adjustment = "CW 00:05";
    const std::string text = build_screws_tilt_share_text(results);

    helix::test::OverlayNavScope nav(test_screen());
    auto& share = helix::ui::get_screws_tilt_share_overlay();
    REQUIRE(share.open(results));
    process_lvgl(400);
    lv_obj_t* qr = only_qrcode(share.get_root());
    CHECK(payload(qr) == text);
    CHECK(shown_within(qr, share.get_root()));
    share.destroy_overlay_ui();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "CrashReportModal shows the issue URL as a QR only once the report falls back to "
                 "the phone",
                 "[qr_modal][crash_report]") {
    helix::ScopedEnv no_uploads("HELIX_DIAGNOSTIC_UPLOADS", "0");
    const fs::path dir = fs::temp_directory_path() / "helix_test_qr_modal_frames";
    fs::create_directories(dir);

    CrashReporter reporter;
    reporter.init(dir.string());
    CrashReporter::CrashReport report;
    report.signal = 11;
    report.signal_name = "SIGSEGV";
    report.app_version = "1.2.3";
    report.timestamp = "2026-11-20T12:00:00Z";
    const std::string url = reporter.generate_github_url(report);
    REQUIRE_FALSE(url.empty());

    CrashReportModal modal(reporter);
    modal.set_report(report);
    REQUIRE(modal.show_modal(test_screen()));
    lv_obj_t* dialog = modal.dialog();
    CHECK(qrcode_count(dialog) == 0);

    lv_obj_t* send = lv_obj_find_by_name(dialog, "modal_send_btn");
    REQUIRE(send != nullptr);
    lv_obj_send_event(send, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* qr = only_qrcode(dialog);
    CHECK(payload(qr) == url);
    CHECK(shown_within(qr, dialog));

    modal.hide();
    reporter.shutdown();
    fs::remove_all(dir);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The WiFi setup hint's code joins the setup network, then opens the setup page",
                 "[qr_modal][setup_qr]") {
    bool settings_picked = false;
    lv_obj_t* dialog = helix::ui::show_wifi_setup_hint("HelixScreen-8CFD", "4.3.2.1", false,
                                                       [&] { settings_picked = true; });
    REQUIRE(dialog != nullptr);
    lv_obj_update_layout(dialog);
    lv_obj_t* qr = only_qrcode(dialog);
    CHECK(payload(qr) == "WIFI:T:nopass;S:HelixScreen-8CFD;;");
    // A camera reads this code off a dark dialog, so it carries its own light border.
    CHECK(reinterpret_cast<lv_qrcode_t*>(qr)->quiet_zone);
    CHECK(shown_within(qr, dialog));
    Modal::hide(dialog);
    process_lvgl(400);
    CHECK_FALSE(settings_picked);

    dialog = helix::ui::show_wifi_setup_hint("HelixScreen-8CFD", "4.3.2.1", true,
                                             [&] { settings_picked = true; });
    REQUIRE(dialog != nullptr);
    CHECK(payload(only_qrcode(dialog)) == "http://4.3.2.1/");
    lv_obj_t* button = lv_obj_find_by_name(dialog, "btn_ok");
    REQUIRE(button != nullptr);
    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    process_lvgl(400);
    CHECK(settings_picked);
}

TEST_CASE_METHOD(LVGLUITestFixture, "A backdrop tap or ESC leaves the WiFi setup hint up",
                 "[qr_modal][setup_qr]") {
    bool settings_picked = false;
    lv_obj_t* dialog = helix::ui::show_wifi_setup_hint("HelixScreen-8CFD", "4.3.2.1", false,
                                                       [&] { settings_picked = true; });
    REQUIRE(dialog != nullptr);
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);

    lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
    process_lvgl(400);
    REQUIRE(ModalStack::instance().top_dialog() == dialog);
    CHECK_FALSE(ModalStack::instance().is_exiting(backdrop));

    uint32_t key = LV_KEY_ESC;
    lv_obj_send_event(backdrop, LV_EVENT_KEY, &key);
    process_lvgl(400);
    CHECK(ModalStack::instance().top_dialog() == dialog);
    CHECK_FALSE(ModalStack::instance().is_exiting(backdrop));
    CHECK_FALSE(settings_picked);
    Modal::hide(dialog);
    process_lvgl(400);
}

TEST_CASE("parse_spoolman_id reads every Spoolman form and rejects the rest", "[qr_decoder]") {
    struct Row {
        const char* text;
        int id;
    };
    const Row rows[] = {
        {"web+spoolman:s-42", 42},
        {"SM:SPOOL=123", 123},
        // A barcode scanner using Caps Lock, not Shift, sends '=' for '+' and ';' for ':'.
        {"web=spoolman;s-97", 97},
        {"https://spoolman.local/view/spool/7", 7},
        {"https://host/spool/99/", 99},
        {"https://spoolman.local:7912/spool/show/42/", 42},
        {"http://10.0.0.5/spool/show/123", 123},
        {"web+spoolman:s-0", 0},
        {"Hello World", -1},
        {"", -1},
        {"web+spoolman:s-99999999999999999", -1},
        {"SM:SPOOL=99999999999999999", -1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.text);
        CHECK(QrDecoder::parse_spoolman_id(row.text) == row.id);
    }
}

// QrDecoder lifecycle tests

TEST_CASE("QrDecoder: decode with null data returns failure", "[qr_decoder]") {
    QrDecoder decoder;
    auto result = decoder.decode(nullptr, 100, 100);
    REQUIRE_FALSE(result.success);
}

// Tagged [slow] because it spawns a real poll thread against a non-routable IP.
// Excluded from parallel test shards (make test-run uses ~[slow]).
// Run separately: ./build/bin/helix-tests "[slow]"
TEST_CASE("SnapshotQrScanner destructor stops cleanly", "[qr][slow]") {
    auto scanner = std::make_unique<SnapshotQrScanner>();
    // A closed localhost port refuses at once on every host; a non-routable address
    // can be black-holed and stall the join for the whole HTTP timeout.
    scanner->start("http://127.0.0.1:1/snapshot", [](lv_draw_buf_t*) {}, [](int) {}, nullptr);
    REQUIRE(scanner->is_running());
    scanner.reset(); // destructor should join the poll thread promptly
}

TEST_CASE("QrDecoder spoolman ID parsing", "[qr]") {
    const std::pair<const char*, int> rows[] = {
        {"web+spoolman:s-42", 42},
        {"WEB+SPOOLMAN:S-3", 3},
        {"Web+Spoolman:S-12", 12},
        {"WEB=SPOOLMAN;S-5", 5}, // Caps-Lock-only scanner: '+' arrives as '=', ':' as ';'
        {"SM:SPOOL=123", 123},
        {"http://spoolman.local/spool/5", 5},
        {"https://example.com/api/v1/spool/99/info", 99},
        {"random text", -1},
        {"", -1},
        {"web+spoolman:s-", -1},
        {"SM:SPOOL=abc", -1},
    };
    for (const auto& [text, id] : rows) {
        CAPTURE(text);
        CHECK(QrDecoder::parse_spoolman_id(text) == id);
    }
}

// QrScannerOverlay behind the screensaver: the camera stops, the caller's
// result and cancel callbacks survive for the scan after the wake.

TEST_CASE_METHOD(LVGLUITestFixture, "a screensaver suspend keeps the scanner's caller callbacks",
                 "[qr_scanner][suspend]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    auto& nav = NavigationManager::instance();
    nav.set_panels(panels.data());
    auto& queue = helix::ui::UpdateQueue::instance();

    int cancels = 0;
    get_qr_scanner_overlay().show(
        lv_screen_active(), 0, [](const SpoolInfo&) {}, [&cancels]() { ++cancels; });
    queue.drain();
    nav.suspend_active();
    queue.drain();
    nav.resume_active();
    queue.drain();

    lv_event_cb_t close = lv_xml_get_event_cb(nullptr, "on_qr_scanner_close");
    REQUIRE(close != nullptr);
    close(nullptr);
    queue.drain();
    CHECK(cancels == 1);

    // Closing the scanner dropped them, so a stray close reaches no caller.
    close(nullptr);
    queue.drain();
    CHECK(cancels == 1);
    StaticPanelRegistry::instance().destroy_all();
    queue.drain();
}
