// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the clog detection config modal: the source and mode buttons and the two
// sliders are clicked through the shipped dialog, and Save is pinned by what it stores for the
// widget and which detection-mode command it sends.

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_home_layout.h"
#include "ams_backend_mock.h"
#include "ams_clog_detection.h"
#include "ams_state.h"
#include "app_globals.h"
#include "clog_detection_config_modal.h"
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
        ModalStack::instance().clear();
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

    /// Opens the modal on a home layout whose clog widget stores @p stored.
    void open(const nlohmann::json& stored = nlohmann::json::object()) {
        layout = std::make_unique<helix::test::ScopedHomeLayout>(nlohmann::json::array(
            {{{"id", kWidgetId}, {"enabled", true}, {"col", 0}, {"row", 0}, {"config", stored}}}));
        REQUIRE(Modal::show_owned(std::make_unique<ClogDetectionConfigModal>(kWidgetId, "home"),
                                  lv_screen_active()));
        pump();
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
        client.clear_gcode_script_history();
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(ModalStack::instance().top_dialog(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    void click(const char* name) {
        lv_obj_send_event(named(name), LV_EVENT_CLICKED, nullptr);
        pump();
    }

    void drag_slider_to(const char* name, int pos) {
        lv_obj_t* s = named(name);
        lv_slider_set_value(s, pos, LV_ANIM_OFF);
        lv_obj_send_event(s, LV_EVENT_VALUE_CHANGED, nullptr);
        pump();
    }

    void save() {
        helix::test::answer_top_modal("btn_primary");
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
                 "Clog config: a source and a danger zone picked are stored for the widget on Save",
                 "[clog_config][ui_interaction]") {
    open();
    click("btn_source_encoder");
    drag_slider_to("threshold_slider", 65);
    // Nothing is stored until Save.
    CHECK_FALSE(stored().contains("source"));

    save();
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(stored().value("source", -1) == 1);
    CHECK(stored().value("danger_threshold", -1) == 65);
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: Save redraws the tile it was opened from",
                 "[clog_config][ui_interaction][clog_detection]") {
    PanelWidgetManager::instance().init_widget_subjects();
    layout = std::make_unique<helix::test::ScopedHomeLayout>(
        nlohmann::json::array({{{"id", kWidgetId}, {"enabled", true}, {"col", 0}, {"row", 0}}}));
    PanelWidgetHarness<ClogDetectionWidget> tile(test_screen(), kWidgetId);
    pump();
    lv_subject_t* danger = lv_xml_get_subject(nullptr, "clog_detection_danger_pct");
    REQUIRE(danger != nullptr);
    REQUIRE(lv_subject_get_int(danger) != 65);

    tile.widget().on_edit_configure();
    pump();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    drag_slider_to("threshold_slider", 65);
    save();

    CHECK(lv_subject_get_int(danger) == 65);
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: Cancel stores and sends nothing",
                 "[clog_config][ui_interaction]") {
    open({{"source", 1}, {"danger_threshold", 40}});
    click("btn_source_auto");
    click("btn_mode_manual");
    drag_slider_to("threshold_slider", 80);

    helix::test::answer_top_modal("btn_secondary");

    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(stored().value("source", -1) == 1);
    CHECK(stored().value("danger_threshold", -1) == 40);
    CHECK(mode_commands().empty());
}

TEST_CASE_METHOD(ClogConfigFixture,
                 "Clog config: only the sources the backend reports can be picked, and a stored "
                 "source it lacks falls back to Auto",
                 "[clog_config][ui_interaction]") {
    open({{"source", 3}});
    CHECK_FALSE(lv_obj_is_hidden(named("btn_source_encoder")));
    CHECK(lv_obj_is_hidden(named("btn_source_flowguard")));
    CHECK(lv_obj_is_hidden(named("btn_source_afc")));

    save();
    CHECK(stored().value("source", -1) == 0);
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: the length slider is live only in manual mode",
                 "[clog_config][ui_interaction]") {
    open();
    lv_obj_t* section = named("det_length_section");
    CHECK(lv_obj_has_state(section, LV_STATE_DISABLED));

    click("btn_mode_manual");
    CHECK_FALSE(lv_obj_has_state(section, LV_STATE_DISABLED));

    click("btn_mode_auto");
    CHECK(lv_obj_has_state(section, LV_STATE_DISABLED));
}

TEST_CASE_METHOD(ClogConfigFixture, "Clog config: Save sends the mode command only for a change",
                 "[clog_config][ui_interaction]") {
    SECTION("saving what the printer already has sends nothing") {
        open();
        save();
        CHECK(mode_commands().empty());
    }
    SECTION("manual without moving the length sends the mode alone") {
        open();
        click("btn_mode_manual");
        save();
        const auto sent = mode_commands();
        REQUIRE(sent.size() == 1);
        CHECK(sent[0] == "CLOG_MODE 1");
    }
    SECTION("manual with the length moved sends both") {
        open();
        click("btn_mode_manual");
        drag_slider_to("det_length_slider", 14);
        save();
        const auto sent = mode_commands();
        REQUIRE(sent.size() == 1);
        CHECK(sent[0] == "CLOG_MODE 1 14");
    }
    SECTION("a source or danger zone change alone sends no command") {
        open();
        click("btn_source_encoder");
        drag_slider_to("threshold_slider", 30);
        save();
        CHECK(mode_commands().empty());
    }
}
