// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spaghetti_detection_modal.h"

#include "printer_state.h"

// LVGLUITestFixture registers ALL XML components (via
// helix::register_xml_components()), including spaghetti_detection_modal.xml,
// so the modal can be created from XML inside the test.
#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "abort_manager.h"
#include "app_globals.h"
#include "camera_frame.h"
#include "camera_stream.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "settings_manager.h"
#include "u1_stock_detection_source.h"

#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

class ModalFixture : public LVGLUITestFixture {
  public:
    /// Shows a modal prepared by @p setup. The stack owns it and frees it a tick
    /// after it closes.
    SpaghettiDetectionModal* open(const std::function<void(SpaghettiDetectionModal&)>& setup) {
        auto owned = std::make_unique<SpaghettiDetectionModal>();
        auto* modal = owned.get();
        setup(*modal);
        REQUIRE(Modal::show_owned(std::move(owned), test_screen()));
        return modal;
    }
    void close(SpaghettiDetectionModal* modal) {
        modal->hide();
        process_lvgl(50);
    }
    static lv_obj_t* part(SpaghettiDetectionModal* modal, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(modal->dialog(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }
};

} // namespace

TEST_CASE_METHOD(ModalFixture, "SpaghettiDetectionModal buttons run their callbacks",
                 "[detection][modal][ui_integration]") {
    // Resume and Abort close the modal; Tune and Turn off leave the print's
    // decision on screen.
    struct Row {
        const char* button;
        int which;
        bool stays;
    };
    const Row rows[] = {
        {"btn_primary", 0, false},
        {"btn_secondary", 1, false},
        {"btn_tertiary", 2, true},
        {"btn_quaternary", 3, true},
    };
    for (const Row& r : rows) {
        CAPTURE(r.button);
        int calls[4] = {};
        auto* modal = open([&](SpaghettiDetectionModal& m) {
            m.set_on_resume([&] { ++calls[0]; });
            m.set_on_abort([&] { ++calls[1]; });
            m.set_on_tune([&] { ++calls[2]; });
            m.set_on_disable([&] { ++calls[3]; });
            m.set_detection("detected noodle", nullptr);
        });
        lv_obj_send_event(part(modal, r.button), LV_EVENT_CLICKED, nullptr);
        for (int i = 0; i < 4; ++i) {
            CHECK(calls[i] == (i == r.which ? 1 : 0));
        }
        // A closed modal is freed a tick later: only an open one is touched again.
        if (r.stays) {
            CHECK(modal->is_visible());
            close(modal);
        } else {
            process_lvgl(50);
            CHECK(ModalStack::instance().top_component_name().empty());
        }
    }
}

// A dead Tune button is worse than none.
TEST_CASE_METHOD(ModalFixture, "SpaghettiDetectionModal hides the Tune row declaratively",
                 "[detection][modal][1378]") {
    for (const bool tuner : {false, true}) {
        CAPTURE(tuner);
        auto* modal = open([&](SpaghettiDetectionModal& m) {
            if (tuner) {
                m.set_on_tune([] {});
            }
            m.set_detection("detected noodle", nullptr);
        });
        CHECK(lv_obj_is_hidden(part(modal, "btn_tertiary")) != tuner);
        CHECK(lv_obj_is_hidden(part(modal, "div_tertiary")) != tuner);
        close(modal);
    }
}

TEST_CASE_METHOD(ModalFixture, "SpaghettiDetectionModal preview follows the camera frame",
                 "[detection][modal][1506]") {
    helix::CameraFrame frame;
    frame.w = 32;
    frame.h = 18;
    frame.bgr.assign(32u * 18u * 3u, 0x40);

    SECTION("hidden without a frame, shown when one arrives") {
        auto* modal = open([](SpaghettiDetectionModal& m) { m.set_detection("detected noodle"); });
        lv_obj_t* preview = part(modal, "detection_preview");
        CHECK(lv_obj_is_hidden(preview));
        modal->attach_frame(frame);
        CHECK_FALSE(lv_obj_is_hidden(preview));
        close(modal);
    }
    SECTION("a frame before show is shown") {
        auto* modal =
            open([&](SpaghettiDetectionModal& m) { m.set_detection("detected noodle", &frame); });
        lv_obj_t* preview = part(modal, "detection_preview");
        CHECK_FALSE(lv_obj_is_hidden(preview));
        CHECK(lv_image_get_src(preview) != nullptr);
        close(modal);
    }
    SECTION("snapshot landing after close is dropped without touching the modal") {
        std::function<void(std::string)> pending;
        helix::CameraFrameSources src;
        src.stream_frame = [](int, int) { return helix::CameraFrame{}; };
        src.snapshot = [] {
            return helix::SnapshotTarget{
                "http://cam/snapshot", [](const std::string& j, int w, int h) {
                    return helix::CameraStream::decode_snapshot(j, w, h, {});
                }};
        };
        src.fetch = [&](const std::string&, std::function<void(std::string)> done) {
            pending = std::move(done);
        };
        auto* modal = open([&](SpaghettiDetectionModal& m) {
            m.set_detection("detected noodle");
            m.request_camera_frame(src);
        });
        REQUIRE(pending);
        close(modal); // the entry frees the modal
        std::ifstream in("assets/test_timelapse/benchy_timelapse_20260310.thumb.jpg",
                         std::ios::binary);
        pending(std::string(std::istreambuf_iterator<char>(in), {}));
        helix::ui::UpdateQueue::instance().drain();
    }
}

// present_detection: the response ladder, end to end
// DetectionManager maps settings + policy to Suppressed / WarnOnly /
// PauseAndRespond; present_detection is what each response does to the user.
// A mock print makes the pause half real: SDCARD_PRINT_FILE reaches PREHEAT
// synchronously, PREHEAT is pausable, and printer.print.pause is a
// synchronous mock handler.

namespace {

using ToastRecord = std::pair<ToastSeverity, std::string>;

class PresenterFixture : public LVGLUITestFixture {
  public:
    PresenterFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        SettingsManager::instance().init_subjects();
        helix::detection::DetectionManager::instance().reset_for_test();

        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());
        get_printer_state().init_subjects(false);

        helix::ui::set_test_toast_hook(
            [this](ToastSeverity s, const std::string& m, uint32_t) { toasts.emplace_back(s, m); });
    }

    ~PresenterFixture() override {
        helix::ui::set_test_toast_hook(nullptr);
        set_moonraker_api(previous_api_);
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    helix::detection::DetectionEvent spaghetti_event(bool already_paused) const {
        helix::detection::DetectionEvent e;
        e.source_id = "u1_stock";
        e.kind = helix::detection::DetectionKind::Spaghetti;
        e.attributable = true;
        e.already_paused = already_paused;
        e.message = "noodle detected";
        return e;
    }

    // The K2 shape: our own detection, carrying a confidence the presenter
    // composes into the translated message. The raw message deliberately does
    // NOT match the composed form, so the assertion can tell them apart.
    helix::detection::DetectionEvent k2_event() const {
        helix::detection::DetectionEvent e = spaghetti_event(false);
        e.source_id = "k2_stock";
        e.confidence = 0.78f;
        return e;
    }

    static std::string modal_text(const char* widget) {
        ModalStack& stack = ModalStack::instance();
        lv_obj_t* dialog = stack.top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* label = lv_obj_find_by_name(dialog, widget);
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::vector<ToastRecord> toasts;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(PresenterFixture, "present_detection response ladder",
                 "[detection][modal][presenter]") {
    using helix::detection::DetectionPolicy;
    using Phase = MoonrakerClientMock::MockPrintPhase;
    struct Row {
        const char* name;
        bool enabled;
        bool pause_setting;
        DetectionPolicy policy;
        bool already_paused;
        bool k2;
        int toasts;
        const char* text; // the modal's message; nullptr: no modal
        MoonrakerClientMock::MockPrintPhase phase;
    };
    const Row row =
        GENERATE(Row{"detection off", false, true, DetectionPolicy::DeferToSource, false, false, 0,
                     nullptr, Phase::PREHEAT},
                 Row{"notify policy", true, true, DetectionPolicy::NotifyOnly, false, false, 1,
                     nullptr, Phase::PREHEAT},
                 // A print the firmware paused still owes the Resume/Abort decision.
                 Row{"setting off, self-paused", true, false, DetectionPolicy::DeferToSource, true,
                     false, 0, "noodle detected", Phase::PREHEAT},
                 Row{"pauses here", true, true, DetectionPolicy::DeferToSource, false, false, 0,
                     "noodle detected", Phase::PAUSED},
                 Row{"not paused twice", true, true, DetectionPolicy::DeferToSource, true, false, 0,
                     "noodle detected", Phase::PREHEAT},
                 // lv_tr hands back the key with no locale loaded; the composed form proves the
                 // percentage took the translated path, not the source's message.
                 Row{"with a confidence", true, true, DetectionPolicy::DeferToSource, false, true,
                     0, "Spaghetti detected (78%)", Phase::PAUSED});
    INFO(row.name);

    SettingsManager::instance().set_detection_enabled(row.enabled);
    SettingsManager::instance().set_detection_pause_on_detect(row.pause_setting);
    mock_client.gcode_script("SDCARD_PRINT_FILE FILENAME=3DBenchy.gcode");
    REQUIRE(mock_client.get_print_phase() == Phase::PREHEAT);

    helix::detection::present_detection(row.k2 ? k2_event() : spaghetti_event(row.already_paused),
                                        row.policy);

    CHECK(mock_client.get_print_phase() == row.phase);
    REQUIRE(toasts.size() == static_cast<size_t>(row.toasts));
    if (row.toasts) {
        CHECK(toasts[0].first == ToastSeverity::WARNING);
        CHECK_FALSE(toasts[0].second.empty());
    }
    if (row.text) {
        CHECK(ModalStack::instance().top_component_name() == "spaghetti_detection_modal");
        CHECK(modal_text("detection_text") == row.text);
        ModalStack::instance().clear();
    } else {
        CHECK(ModalStack::instance().top_component_name().empty());
    }
}

// A dirty bed stopped a print the printer cannot resume: it always gets the
// bed check modal, whatever the spaghetti settings say, and never the
// spaghetti one. The modal belongs to the job paused when it opened.
namespace {

class BedCheckPresenterFixture : public PresenterFixture {
  public:
    BedCheckPresenterFixture() : u1(MoonrakerClientMock::PrinterType::SNAPMAKER_U1) {
        SettingsManager::instance().set_detection_enabled(false);
        set_moonraker_client(&u1);
        auto& m = helix::detection::DetectionManager::instance();
        m.register_source(std::make_unique<helix::detection::U1StockSource>(nullptr));
        m.apply_objects_list_for_test(nlohmann::json::array({"defect_detection"}));
        printer({{"state", "printing"}, {"filename", "3DBenchy.gcode"}});
        printer({{"state", "paused"}});

        helix::detection::DetectionEvent e = spaghetti_event(true);
        e.kind = helix::detection::DetectionKind::DirtyBed;
        e.message = "detected dirty bed";
        helix::detection::present_detection(e, helix::detection::DetectionPolicy::DeferToSource);
        settle();
        REQUIRE(ModalStack::instance().top_component_name() == "bed_check_modal");
        dialog = ModalStack::instance().top_dialog();
        mock_client.clear_gcode_script_history();
    }

    ~BedCheckPresenterFixture() override {
        ModalStack::instance().clear();
        process_lvgl(20);
        printer({{"state", "standby"}});
        set_moonraker_client(nullptr);
        helix::detection::DetectionManager::instance().reset_for_test();
        SettingsManager::instance().set_detection_enabled(true);
    }

    void printer(const nlohmann::json& print_stats) {
        get_printer_state().update_from_status(nlohmann::json{{"print_stats", print_stats}});
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    void click(const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(dialog, name);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        settle();
    }

    MoonrakerClientMock u1;
    lv_obj_t* dialog = nullptr;
};

} // namespace

TEST_CASE_METHOD(BedCheckPresenterFixture, "a dirty bed shows the bed check modal",
                 "[detection][modal][presenter][bed_check]") {
    CHECK(toasts.empty());
    lv_obj_t* turn_off = lv_obj_find_by_name(dialog, "btn_tertiary");
    REQUIRE(turn_off != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(turn_off));

    // Turn off bed check: the printer is told, the button goes, and the
    // print's Restart/Cancel decision stays on screen.
    click("btn_tertiary");
    CHECK(u1.last_send_script() == "DEFECT_DETECTION_CONFIG CLEAN_BED_ENABLE=0");
    CHECK(ModalStack::instance().top_component_name() == "bed_check_modal");
    CHECK(lv_obj_is_hidden(turn_off));
    REQUIRE(toasts.size() == 1);
    CHECK_FALSE(toasts[0].second.empty());

    // Restart print: the job the printer cannot resume is dropped and its
    // file started again.
    click("btn_primary");
    const auto& sent = mock_client.gcode_script_history();
    REQUIRE(sent.size() >= 2);
    CHECK(sent[0] == "SDCARD_RESET_FILE");
    CHECK(sent[1] == "CANCEL_PRINT_BASE");
    CHECK(mock_client.get_print_phase() != MoonrakerClientMock::MockPrintPhase::IDLE);
    CHECK(ModalStack::instance().top_component_name() != "bed_check_modal");
}

TEST_CASE_METHOD(BedCheckPresenterFixture, "the bed check modal closes when the pause ends",
                 "[detection][modal][presenter][bed_check]") {
    // Cancelled from another client.
    printer({{"state", "cancelled"}});
    CHECK(ModalStack::instance().top_component_name() != "bed_check_modal");
}

TEST_CASE_METHOD(BedCheckPresenterFixture,
                 "the bed check modal refuses to act on a job other than its own",
                 "[detection][modal][presenter][bed_check]") {
    // Cancelled elsewhere, another file started and paused, all before the
    // modal saw a frame outside PAUSED.
    printer({{"filename", "other_part.gcode"}});
    REQUIRE(ModalStack::instance().top_component_name() == "bed_check_modal");

    SECTION("Restart") {
        click("btn_primary");
    }
    SECTION("Cancel") {
        click("btn_quaternary");
        CHECK_FALSE(helix::AbortManager::instance().is_aborting());
    }
    CHECK(mock_client.gcode_script_history().empty());
    CHECK(mock_client.get_print_phase() == MoonrakerClientMock::MockPrintPhase::IDLE);
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].first == ToastSeverity::WARNING);
    CHECK_FALSE(toasts[0].second.empty());
    CHECK(ModalStack::instance().top_component_name() != "bed_check_modal");
}

TEST_CASE_METHOD(BedCheckPresenterFixture, "ESC closes the bed check modal without cancelling",
                 "[detection][modal][presenter][bed_check]") {
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    uint32_t key = LV_KEY_ESC;
    lv_obj_send_event(backdrop, LV_EVENT_KEY, &key);
    settle();

    CHECK(ModalStack::instance().top_component_name() != "bed_check_modal");
    CHECK_FALSE(helix::AbortManager::instance().is_aborting());
    CHECK(mock_client.gcode_script_history().empty());
}

// "Turn off detection" on a U1 tells the printer too: its firmware pauses on
// its own, so hiding HelixScreen's dialog alone would leave prints stopping
// with nothing on screen.
TEST_CASE_METHOD(PresenterFixture, "Turn off detection switches a U1's own detection off",
                 "[detection][modal][presenter][detection_switch]") {
    MoonrakerClientMock u1(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    set_moonraker_client(&u1);
    auto& m = helix::detection::DetectionManager::instance();
    m.register_source(std::make_unique<helix::detection::U1StockSource>(nullptr));
    SettingsManager::instance().set_detection_enabled(true);
    m.apply_objects_list_for_test(nlohmann::json::array({"defect_detection"}));
    helix::ui::UpdateQueue::instance().drain();

    helix::detection::present_detection(spaghetti_event(true),
                                        helix::detection::DetectionPolicy::DeferToSource);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ModalStack::instance().top_component_name() == "spaghetti_detection_modal");
    lv_obj_t* turn_off = lv_obj_find_by_name(ModalStack::instance().top_dialog(), "btn_quaternary");
    REQUIRE(turn_off != nullptr);
    u1.clear_gcode_script_history();

    lv_obj_send_event(turn_off, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);

    CHECK_FALSE(SettingsManager::instance().get_detection_enabled());
    CHECK(u1.gcode_script_history() ==
          std::vector<std::string>{"DEFECT_DETECTION_CONFIG NOODLE_ENABLE=0"});

    ModalStack::instance().clear();
    process_lvgl(20);
    set_moonraker_client(nullptr);
    m.reset_for_test();
    SettingsManager::instance().set_detection_enabled(true);
}
