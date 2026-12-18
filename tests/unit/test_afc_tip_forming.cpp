// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_tip_forming.cpp
 * @brief AFC's tip forming capability: what it reads from configfile.settings, the
 *        commands a tune sends, and the AFC.cfg lines a save writes (#2187).
 *
 * Run with: ./build/bin/helix-tests "[afc_tip_forming]"
 */

#include "ams_backend_afc.h"
#include "ams_tip_forming.h"
#include "test_helpers/afc_test_fixtures.h"
#include "test_helpers/mock_client_subclass.h"
#include "tip_forming.h"

using namespace helix;

namespace {

/// A configfile query answer holding [AFC] and [AFC_form_tip] as Klipper keys them.
/// An empty @p form_tip_cmd leaves the option out, as Klipper does for a None default.
nlohmann::json settings_response(const std::string& form_tip_cmd, bool with_section,
                                 bool tool_cut = false, bool form_tip = false) {
    nlohmann::json settings = {{"afc", {{"tool_cut", tool_cut}, {"form_tip", form_tip}}}};
    if (!form_tip_cmd.empty()) {
        settings["afc"]["form_tip_cmd"] = form_tip_cmd;
    }
    if (with_section) {
        settings["afc_form_tip"] = {
            {"cooling_moves", 4}, {"unloading_speed_start", 40.0}, {"unloading_speed", 15.0}};
    }
    return {{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}};
}

class TipBackend : public AmsBackendAfcTestHelper {
  public:
    TipBackend() {
        initialize_test_lanes(4);
    }
    TipBackend(helix::IMoonrakerAPI* api, helix::IMoonrakerClient* client)
        : AmsBackendAfcTestHelper(api, client) {
        initialize_test_lanes(4);
    }
    bool toolhead_homed() const override {
        return true;
    }
    void answer(const std::string& form_tip_cmd, bool with_section, bool tool_cut = false,
                bool form_tip = false) {
        AfcTestAccess::apply_configfile_topology(
            *this, parse_configfile_topology(
                       settings_response(form_tip_cmd, with_section, tool_cut, form_tip)));
    }
};

tip::TipFormValues tuned();

/// Answers the configfile query from settings the test changes between restarts.
class SettingsClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    nlohmann::json response;
    int queries = 0;

    helix::RequestId send_jsonrpc(
        const std::string& method, const nlohmann::json& params,
        helix::SharedCallback<void(const nlohmann::json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "printer.objects.query" && params.contains("objects") &&
            params["objects"].contains("configfile")) {
            ++queries;
            if (success_cb) {
                success_cb(response);
            }
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }
};

/// A backend whose AFC.cfg lives in a mock config root, so a save reads and writes it.
class SaveFixture : public LVGLTestFixture {
  public:
    SaveFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        backend = std::make_unique<TipBackend>(api.get(), &client);
        backend->answer("AFC", true);
    }
    ~SaveFixture() override {
        backend.reset();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// The save's answer, once every hop has run.
    std::pair<bool, std::string> save(bool turn_on) {
        std::pair<bool, std::string> answer{false, "no answer"};
        backend->as<ITipForming>()->save_tip_forming(
            tuned(), turn_on, [&answer](bool ok, const std::string& e) { answer = {ok, e}; });
        helix::ui::UpdateQueue::instance().drain_until_empty();
        return answer;
    }
    std::string written() {
        return api->transfers_mock().get_uploaded_config("AFC/AFC.cfg").value_or("");
    }

    MoonrakerClientMock client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<TipBackend> backend;
};

const char* kAfcCfg = R"([AFC]
form_tip: False

[AFC_form_tip]
cooling_moves: 4            # strokes
unloading_speed_start: 40
unloading_speed: 15
)";

tip::TipFormValues tuned() {
    tip::TipFormValues v = tip::values_from_settings(
        {{"cooling_moves", 4}, {"unloading_speed_start", 40.0}, {"unloading_speed", 15.0}});
    v.cooling_moves = 8;
    v.unloading_speed_start = 80;
    v.unloading_speed = 40;
    return v;
}

} // namespace

TEST_CASE("AFC reads its tip forming values and macro from configfile.settings",
          "[afc_tip_forming]") {
    const auto topo =
        AmsBackendAfc::parse_configfile_topology(settings_response("AFC", /*with_section=*/true));
    REQUIRE(topo.tip_form.has_value());
    CHECK(topo.tip_form->cooling_moves == 4);
    CHECK(topo.tip_form->unloading_speed == Catch::Approx(15.0f));
    CHECK(topo.form_tip_cmd == "AFC");
    CHECK_FALSE(AmsBackendAfc::parse_configfile_topology(settings_response("AFC", false))
                    .tip_form.has_value());
}

TEST_CASE("AFC tip forming is tunable only with its own routine configured", "[afc_tip_forming]") {
    TipBackend b;
    auto* tf = b.as<ITipForming>();
    REQUIRE(tf != nullptr);
    CHECK_FALSE(tf->tip_forming_unavailable_reason().empty()); // nothing read yet

    SECTION("no [AFC_form_tip]") {
        b.answer("AFC", false);
        CHECK_FALSE(tf->tip_forming_unavailable_reason().empty());
    }
    SECTION("AFC's own routine") {
        b.answer("AFC", true);
        CHECK(tf->tip_forming_unavailable_reason().empty());
        CHECK(tf->tip_forming_values().unloading_speed_start == Catch::Approx(40.0f));
    }
    SECTION("a custom macro") {
        b.answer("_MY_TIP", true);
        CHECK_FALSE(tf->tip_forming_unavailable_reason().empty());
    }
    SECTION("no routine named, which AFC reads as None") {
        b.answer("", true);
        CHECK_FALSE(tf->tip_forming_unavailable_reason().empty());
    }
}

TEST_CASE("AFC's cutter and tip forming switches come from configfile.settings",
          "[afc_tip_forming]") {
    TipBackend b; // AFC.cfg never downloaded
    b.answer("AFC", true, /*tool_cut=*/true, /*form_tip=*/true);
    CHECK(b.as<ITipForming>()->tip_forming_cutter_on());
    CHECK(b.as<ITipForming>()->tip_forming_enabled());
}

TEST_CASE("AFC answers a refused SET_TIP_FORMING", "[afc_tip_forming]") {
    TipBackend b;
    b.answer("AFC", true);
    bool ok = true;
    b.as<ITipForming>()->apply_tip_forming(tuned(), [&ok](bool o, const std::string&) { ok = o; });
    REQUIRE(b.pending_gcode_error);
    MoonrakerError err;
    err.message = "Unknown command";
    b.pending_gcode_error(err);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(ok);
}

TEST_CASE("AFC tries values with SET_TIP_FORMING and switches unloads with AFC_TOGGLE_MACRO",
          "[afc_tip_forming]") {
    TipBackend b;
    b.answer("AFC", true);
    auto* tf = b.as<ITipForming>();
    tf->apply_tip_forming(tuned(), nullptr);
    CHECK(b.has_gcode(tip::set_command(tuned())));
    // A runtime try is not what the file holds.
    CHECK(tf->tip_forming_values().cooling_moves == 4);

    CHECK_FALSE(tf->tip_forming_enabled());
    tf->set_tip_forming_enabled(true, nullptr);
    CHECK(b.has_gcode("AFC_TOGGLE_MACRO FORM_TIP=1"));
    CHECK(tf->tip_forming_enabled());
}

TEST_CASE("AFC runs a pass's steps on the lane and answers when each ends", "[afc_tip_forming]") {
    TipBackend b;
    auto* tf = b.as<ITipForming>();
    int answers = 0;
    bool last_ok = false;
    auto done = [&](bool ok, const std::string&) {
        ++answers;
        last_ok = ok;
    };

    tf->run_tip_forming_step(ITipForming::Step::Load, 1, done);
    CHECK(b.captured_gcodes.back() == "CHANGE_TOOL LANE=lane2");
    CHECK(answers == 0);
    REQUIRE(b.pending_gcode_complete);
    b.pending_gcode_complete();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(answers == 1);
    CHECK(last_ok);

    tf->run_tip_forming_step(ITipForming::Step::Unload, 1, done);
    CHECK(b.captured_gcodes.back() == "TOOL_UNLOAD LANE=lane2");
    tf->run_tip_forming_step(ITipForming::Step::Eject, 1, done);
    CHECK(b.captured_gcodes.back() == "LANE_UNLOAD LANE=lane2");
    REQUIRE(b.pending_gcode_error);
    MoonrakerError err;
    err.message = "Lane is loaded in toolhead";
    b.pending_gcode_error(err);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(last_ok);

    tf->run_tip_forming_step(ITipForming::Step::Load, 9, done);
    CHECK_FALSE(last_ok); // no such lane
}

TEST_CASE_METHOD(SaveFixture, "AFC's tuner save and another AFC.cfg write both land",
                 "[afc_tip_forming]") {
    // The file as a web editor left it after connect, comments included.
    api->transfers_mock().set_config_files({{"AFC/AFC.cfg", std::string(kAfcCfg) + "# edited\n"}});
    AfcTestAccess::afc_config(*backend) = std::make_unique<AfcConfigManager>(api.get());
    AfcTestAccess::afc_config(*backend)->load_from_string(kAfcCfg, "AFC/AFC.cfg");
    // Another setting's write is still in flight when the tuner saves.
    api->transfers_mock().mock_hold_config_uploads();
    AfcTestAccess::afc_config(*backend)->write_key("AFC", "poop", "True", nullptr);
    std::pair<bool, std::string> answer{false, "no answer"};
    backend->as<ITipForming>()->save_tip_forming(
        tuned(), /*turn_on=*/true, [&answer](bool ok, const std::string& e) { answer = {ok, e}; });
    helix::ui::UpdateQueue::instance().drain_until_empty();
    api->transfers_mock().mock_hold_config_uploads(false);
    api->transfers_mock().release_held_config_uploads();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(answer.first);
    const std::string text = written();
    CHECK(text.find("poop: True") != std::string::npos);
    CHECK(text.find("cooling_moves: 8") != std::string::npos);
    CHECK(text.find("# strokes") != std::string::npos);
    CHECK(text.find("unloading_speed_start: 80") != std::string::npos);
    CHECK(text.find("unloading_speed: 40") != std::string::npos);
    CHECK(text.find("form_tip: True") != std::string::npos);
    CHECK(text.find("# edited") != std::string::npos);
    CHECK(AfcTestAccess::afc_config(*backend)->parser().serialize() == text);
}

TEST_CASE_METHOD(SaveFixture, "AFC's failed save leaves nothing staged", "[afc_tip_forming]") {
    api->transfers_mock().set_config_files({{"AFC/AFC.cfg", kAfcCfg}});
    api->transfers_mock().set_config_file_error(
        "AFC/AFC.cfg", MoonrakerError::file_not_found("download_file", "gone"));
    AfcTestAccess::afc_config(*backend) = std::make_unique<AfcConfigManager>(api.get());
    AfcTestAccess::afc_config(*backend)->load_from_string(kAfcCfg, "AFC/AFC.cfg");

    const auto answer = save(true);
    CHECK_FALSE(answer.first);
    CHECK_FALSE(AfcTestAccess::afc_config(*backend)->has_unsaved_changes());
    CHECK(AfcTestAccess::afc_config(*backend)->parser().serialize().find("cooling_moves: 8") ==
          std::string::npos);
    CHECK(written().find("cooling_moves: 8") == std::string::npos);
}

TEST_CASE_METHOD(SaveFixture, "AFC with no tip forming section in AFC.cfg names the lines to add",
                 "[afc_tip_forming]") {
    api->transfers_mock().set_config_files({{"AFC/AFC.cfg", "[AFC]\nform_tip: True\n"}});
    const auto answer = save(false);
    CHECK_FALSE(answer.first);
    CHECK(answer.second.find("[AFC_form_tip]") != std::string::npos);
    CHECK(answer.second.find("cooling_moves: 8") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC reads its config again on READY and forgets runtime switches",
                 "[afc_tip_forming]") {
    helix::testing::ShutdownFirst<SettingsClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    TipBackend b(nullptr, &client);
    client.response = settings_response("AFC", true, false, /*form_tip=*/false);
    b.on_klippy_ready();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    auto* tf = b.as<ITipForming>();
    REQUIRE(tf->tip_forming_unavailable_reason().empty());
    tf->set_tip_forming_enabled(true, nullptr); // the tune switched it on
    CHECK(tf->tip_forming_enabled());

    // Klipper restarts on a config the user changed meanwhile.
    client.response = settings_response("AFC", true, false, /*form_tip=*/false);
    client.response["result"]["status"]["configfile"]["settings"]["afc_form_tip"]["cooling_moves"] =
        6;
    b.on_klipper_restarted();
    b.on_klippy_ready();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(client.queries == 2);
    CHECK(tf->tip_forming_values().cooling_moves == 6);
    CHECK_FALSE(tf->tip_forming_enabled()); // the runtime switch did not survive
}

TEST_CASE_METHOD(SaveFixture, "AFC writes a tested value the file holds differently",
                 "[afc_tip_forming]") {
    // Klipper read 4 at connect; the file says 6 now; the pass ran 4.
    std::string file = kAfcCfg;
    file.replace(file.find("cooling_moves: 4"), std::string("cooling_moves: 4").size(),
                 "cooling_moves: 6");
    api->transfers_mock().set_config_files({{"AFC/AFC.cfg", file}});
    tip::TipFormValues v = tuned();
    v.cooling_moves = 4;
    bool ok = false;
    backend->as<ITipForming>()->save_tip_forming(v, false,
                                                 [&ok](bool o, const std::string&) { ok = o; });
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(ok);
    CHECK(written().find("cooling_moves: 4") != std::string::npos);
}

TEST_CASE_METHOD(SaveFixture, "AFC writes a key the file holds no readable value for",
                 "[afc_tip_forming]") {
    std::string file = kAfcCfg;
    file.replace(file.find("[AFC_form_tip]\n"), std::string("[AFC_form_tip]\n").size(),
                 "[AFC_form_tip]\nramming_volume:\n");
    api->transfers_mock().set_config_files({{"AFC/AFC.cfg", file}});
    tip::TipFormValues v = tuned(); // ramming 0, which an empty value would read as
    bool ok = false;
    backend->as<ITipForming>()->save_tip_forming(v, false,
                                                 [&ok](bool o, const std::string&) { ok = o; });
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(ok);
    CHECK(written().find("ramming_volume: 0") != std::string::npos);
}

TEST_CASE("AFC's unload steps follow the cutter and tip forming Klipper runs",
          "[afc_tip_forming][tip_method]") {
    TipBackend b; // AFC.cfg never downloaded
    const auto ids = [&b]() {
        std::vector<std::string> v;
        for (const auto& p : b.toolchange_phase_template(StepOperationType::UNLOAD))
            v.push_back(p.id);
        return v;
    };
    using Ids = std::vector<std::string>;

    b.answer("AFC", true, /*tool_cut=*/true, /*form_tip=*/true);
    CHECK(ids() == Ids{"heat", "cut", "form_tip", "unload"});

    // A runtime switch is what the next unload runs.
    b.as<ITipForming>()->set_tip_forming_enabled(false, nullptr);
    CHECK(ids() == Ids{"heat", "cut", "unload"});
}
