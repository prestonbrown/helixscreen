// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_home_layout.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_clog_detection.h"
#include "ams_state.h"
#include "app_globals.h"
#include "clog_detection_overlay.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/clog_detection_widget.h"

#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

constexpr const char* kWidgetId = "clog_detection";

/// A backend with a detection-mode command of its own: "CLOG_MODE <mode> [<length>]".
class ClogConfigBackend : public AmsBackendMock, public IClogDetectionConfig {
  public:
    ClogConfigBackend() : AmsBackendMock(4) {}

    [[nodiscard]] void* capability(TypeTag tag) override {
        if (tag == type_tag<IClogDetectionConfig>()) {
            return static_cast<IClogDetectionConfig*>(this);
        }
        return AmsBackendMock::capability(tag);
    }
    [[nodiscard]] std::optional<std::string>
    clog_detection_mode_gcode(int mode, float length) const override {
        std::string cmd = "CLOG_MODE " + std::to_string(mode);
        if (mode == 1 && length > 0.0f) {
            cmd += " " + std::to_string(static_cast<int>(length));
        }
        return cmd;
    }
    [[nodiscard]] std::optional<float> clog_detection_length_setting() const override {
        return 20.0f;
    }
};

struct ClogConfigFixture : LVGLUITestFixture {
    PrinterState& state = get_printer_state();
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::GENERIC_COREXY};
    std::unique_ptr<MoonrakerAPI> api;
    IMoonrakerAPI* previous_api = nullptr;
    ClogConfigBackend* backend = nullptr;
    std::unique_ptr<helix::test::ScopedHomeLayout> layout;

    ClogConfigFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
        previous_api = get_moonraker_api();
        set_moonraker_api(api.get());

        auto& ams = AmsState::instance();
        ams.init_subjects(false);
        auto owned = std::make_unique<ClogConfigBackend>();
        backend = owned.get();
        backend->set_operation_delay(0);
        ams.set_backend(std::move(owned));
        backend->start();
        // Auto mode on a 20 mm length, encoder reporting; no Flowguard, no buffer fault detection.
        EncoderClogInfo enc;
        enc.enabled = true;
        enc.flow_rate = 80;
        enc.detection_mode = 2;
        enc.detection_length = 20.0f;
        backend->set_encoder_clog_info(enc, 2);
        pump();
    }

    ~ClogConfigFixture() override {
        get_clog_detection_overlay().destroy_overlay_ui();
        NavigationManager::instance().deinit_subjects();
        pump();
        backend->stop();
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        set_moonraker_api(previous_api);
    }

    void pump() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    /// Opens the panel on a home layout whose clog widget stores @p stored.
    void open(const nlohmann::json& stored = nlohmann::json::object()) {
        layout = std::make_unique<helix::test::ScopedHomeLayout>(nlohmann::json::array(
            {{{"id", kWidgetId}, {"enabled", true}, {"col", 0}, {"row", 0}, {"config", stored}}}));
        NavigationManager::instance().init();
        auto& overlay = get_clog_detection_overlay();
        overlay.edit("home", kWidgetId);
        REQUIRE(overlay.show(lv_screen_active()));
        pump();
        REQUIRE(overlay.get_root() != nullptr);
        client.clear_gcode_script_history();
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(get_clog_detection_overlay().get_root(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    void click(const char* name) {
        lv_obj_send_event(named(name), LV_EVENT_CLICKED, nullptr);
        pump();
    }

    static lv_obj_t* slider_in(lv_obj_t* obj) {
        if (lv_obj_check_type(obj, &lv_slider_class))
            return obj;
        for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
            if (lv_obj_t* found = slider_in(lv_obj_get_child(obj, i)))
                return found;
        }
        return nullptr;
    }

    /// Drags the slider of row @p row to @p pos and lets go.
    void drag_slider_to(const char* row, int pos) {
        lv_obj_t* s = slider_in(named(row));
        REQUIRE(s != nullptr);
        lv_slider_set_value(s, pos, LV_ANIM_OFF);
        lv_obj_send_event(s, LV_EVENT_VALUE_CHANGED, nullptr);
        lv_obj_send_event(s, LV_EVENT_RELEASED, nullptr);
        pump();
    }

    nlohmann::json stored() const {
        return PanelWidgetManager::instance().get_widget_config("home").get_widget_config(
            kWidgetId);
    }

    std::vector<std::string> mode_commands() const {
        std::vector<std::string> out;
        for (const auto& g : client.gcode_script_history()) {
            if (g.rfind("CLOG_MODE", 0) == 0) {
                out.push_back(g);
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(ClogConfigFixture,
                 "Clog config: a source and a danger zone picked are stored for the widget at once",
                 "[clog_config][ui_interaction]") {
    open();
    CHECK_FALSE(stored().contains("source"));
    click("btn_source_encoder");
    CHECK(stored().value("source", -1) == 1);
    drag_slider_to("clog_threshold_row", 65);
    CHECK(stored().value("danger_threshold", -1) == 65);
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: the tile redraws when the home screen returns",
                 "[clog_config][ui_interaction][clog_detection]") {
    PanelWidgetManager::instance().init_widget_subjects();
    layout = std::make_unique<helix::test::ScopedHomeLayout>(
        nlohmann::json::array({{{"id", kWidgetId}, {"enabled", true}, {"col", 0}, {"row", 0}}}));
    PanelWidgetHarness<ClogDetectionWidget> tile(test_screen(), kWidgetId);
    pump();
    lv_subject_t* danger = lv_xml_get_subject(nullptr, "clog_detection_danger_pct");
    REQUIRE(danger != nullptr);
    REQUIRE(lv_subject_get_int(danger) != 65);

    tile.widget().set_panel_id("home");
    NavigationManager::instance().init();
    OverlayBase* panel = tile.widget().edit_settings_overlay();
    REQUIRE(panel != nullptr);
    REQUIRE(panel->show(test_screen()));
    pump();
    drag_slider_to("clog_threshold_row", 65);
    // The grid hands the tile the saved config, and draws it again, once the panel is left.
    tile.widget().set_config(stored());
    tile.widget().detach();
    tile.widget().attach(tile.root(), test_screen());

    CHECK(lv_subject_get_int(danger) == 65);
}

TEST_CASE_METHOD(ClogConfigFixture,
                 "Clog config: only the sources the backend reports can be picked, and a stored "
                 "source it lacks falls back to Auto",
                 "[clog_config][ui_interaction]") {
    open({{"source", 3}});
    CHECK_FALSE(lv_obj_is_hidden(named("btn_source_encoder")));
    CHECK(lv_obj_is_hidden(named("btn_source_flowguard")));
    CHECK(lv_obj_is_hidden(named("btn_source_afc")));

    click("btn_source_auto");
    CHECK(stored().value("source", -1) == 0);
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: the length slider is live only in manual mode",
                 "[clog_config][ui_interaction]") {
    open();
    lv_obj_t* slider = slider_in(named("clog_det_length_row"));
    REQUIRE(slider != nullptr);
    CHECK(lv_obj_has_state(slider, LV_STATE_DISABLED));

    click("btn_mode_manual");
    CHECK_FALSE(lv_obj_has_state(slider, LV_STATE_DISABLED));

    click("btn_mode_auto");
    CHECK(lv_obj_has_state(slider, LV_STATE_DISABLED));
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: the mode command goes out once, for a change",
                 "[clog_config][ui_interaction]") {
    SECTION("tapping the mode the printer already has sends nothing") {
        open();
        click("btn_mode_auto");
        CHECK(mode_commands().empty());
    }
    SECTION("manual, then the length moved, sends each change once") {
        open();
        click("btn_mode_manual");
        drag_slider_to("clog_det_length_row", 14);
        const auto sent = mode_commands();
        REQUIRE(sent.size() == 2);
        CHECK(sent[0] == "CLOG_MODE 1");
        CHECK(sent[1] == "CLOG_MODE 1 14");
    }
}

TEST_CASE_METHOD(ClogConfigFixture,
                 "Clog config: a second tap before the first answer is sent, and a late error "
                 "leaves the newer choice standing",
                 "[clog_config][ui_interaction]") {
    open();
    lv_subject_t* mode = lv_xml_get_subject(nullptr, "clog_cfg_mode");
    REQUIRE(mode != nullptr);

    SECTION("Manual, then Auto, with nothing answered in between: both go out") {
        lv_obj_send_event(named("btn_mode_manual"), LV_EVENT_CLICKED, nullptr);
        lv_obj_send_event(named("btn_mode_auto"), LV_EVENT_CLICKED, nullptr);
        pump();
        const auto sent = mode_commands();
        REQUIRE(sent.size() == 2);
        CHECK(sent[0] == "CLOG_MODE 1");
        CHECK(sent[1] == "CLOG_MODE 2");
    }
    SECTION("a length send failing late does not put back a length moved after it") {
        click("btn_mode_manual");
        client.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST, "dropped",
                                                 "CLOG_MODE 1 14");
        // The newer send is still waiting for its answer when the older one fails.
        client.force_next_gcode_dropped_response("CLOG_MODE 1 16");
        lv_obj_t* s = slider_in(named("clog_det_length_row"));
        REQUIRE(s != nullptr);
        for (int pos : {14, 16}) {
            lv_slider_set_value(s, pos, LV_ANIM_OFF);
            lv_obj_send_event(s, LV_EVENT_VALUE_CHANGED, nullptr);
            lv_obj_send_event(s, LV_EVENT_RELEASED, nullptr);
        }
        pump();
        const auto sent = mode_commands();
        REQUIRE(sent.size() == 3);
        CHECK(sent[2] == "CLOG_MODE 1 16");
        CHECK(lv_slider_get_value(s) == 16);
    }
    SECTION("the newest send failing puts the panel back on what the printer confirmed") {
        client.force_next_gcode_error_after_send(MoonrakerErrorType::CONNECTION_LOST, "dropped",
                                                 "CLOG_MODE 1");
        click("btn_mode_manual");
        CHECK(lv_subject_get_int(mode) == 2);
    }
}

// Backend gating for the clog detection panel (#1155).
//
// MMU_TEST_CONFIG is a Happy Hare command, so a command goes out only for a backend that names
// one, and the XML mode and length sections hide on the same signal.

// 1. The gcode decision itself

TEST_CASE("Save sends a detection-mode command for what the user changed", "[clog][gate]") {
    // Before the connect-time query names a version, the pre-3.42 names.
    helix::AmsBackendHappyHare hh(nullptr, nullptr);
    struct Row {
        int mode, original_mode;
        float length, original_length;
        const char* command; // nullptr: nothing goes out
    };
    const Row rows[] = {
        {1, 1, 20.0f, 20.0f, nullptr},
        {1, 1, 15.0f, 20.0f,
         "MMU_TEST_CONFIG enable_clog_detection=1 mmu_calibration_clog_length=15.0"},
        {1, 1, 0.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=1"},
        // Switched to manual without touching the length: the mode alone.
        {1, 2, 20.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=1"},
        // Auto and off never carry a length.
        {2, 1, 12.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=2"},
        {0, 1, 15.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=0"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mode, row.original_mode, row.length, row.original_length);
        const auto sent = ClogDetectionOverlay::detection_save_gcode(
            &hh, row.mode, row.original_mode, row.length, row.original_length);
        CHECK(sent.value_or("") == (row.command ? row.command : ""));
    }
}

TEST_CASE("Detection-mode gcode is never emitted for backends without the setting",
          "[clog][gate]") {
    // AFC is the reported case (#1155): its nearest analogue is the buffer's
    // error_sensitivity, which is not a detection length, so there is no
    // drop-in mapping and sending nothing is correct.
    helix::AmsBackendAfc afc(nullptr, nullptr);
    for (int mode : {0, 1, 2}) {
        CAPTURE(mode);
        REQUIRE_FALSE(ClogDetectionOverlay::build_detection_mode_gcode(&afc, mode, 12.0f));
        REQUIRE_FALSE(ClogDetectionOverlay::build_detection_mode_gcode(nullptr, mode, 0.0f));
    }
}

// 2. The UI half, the XML sections hide on the same signal

TEST_CASE_METHOD(LVGLUITestFixture, "Clog config hides mode/length when the backend has no gcode",
                 "[clog][gate][xml]") {
    // Opening the panel registers the clog_cfg_* subjects and the callbacks in the global
    // XML scope; it is shown on a navigation stack of its own.
    NavigationManager::instance().init();
    auto& overlay = get_clog_detection_overlay();
    overlay.edit("home", "clog_detection");
    REQUIRE(overlay.show(test_screen()));
    lv_obj_t* dlg = overlay.get_root();
    REQUIRE(dlg != nullptr);

    lv_obj_t* mode_section = lv_obj_find_by_name(dlg, "mode_section");
    lv_obj_t* det_length_section = lv_obj_find_by_name(dlg, "det_length_section");
    REQUIRE(mode_section != nullptr);
    REQUIRE(det_length_section != nullptr);

    // The subject name in the XML must be the one the panel actually registers.
    lv_subject_t* supported = lv_xml_get_subject(nullptr, "clog_cfg_mode_supported");
    REQUIRE(supported != nullptr);

    for (const int on : {0, 1}) {
        CAPTURE(on);
        lv_subject_set_int(supported, on);
        lv_obj_update_layout(dlg);
        CHECK(lv_obj_is_hidden(mode_section) == !on);
        CHECK(lv_obj_is_hidden(det_length_section) == !on);
    }

    overlay.destroy_overlay_ui();
    NavigationManager::instance().deinit_subjects();
}
