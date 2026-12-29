// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"
#include "../fake_moonraker_client.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/filament_accounting_cases.h"
#include "../test_helpers/registered_backend.h"
#include "../ui_test_utils.h"
#include "ams_backend_lane_status.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "filament_accounting.h"
#include "filament_accounting_controller.h"
#include "helix_plugin_features.h"
#include "json_utils.h"
#include "moonraker_api.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "tool_state.h"

#include <algorithm>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Filament accounting: who switches the Spoolman active spool, the spool map
// the plugin follows, the choice between the plugin and this screen, and the
// per-spool record the print history shows. The ownership, key and switch
// rules come from the case table the plugin's suite reads too.

using namespace helix;
using json = nlohmann::json;

namespace {

json cases() {
    json parsed = helix::test::filament_accounting_cases();
    REQUIRE_FALSE(parsed.is_discarded());
    return parsed;
}

FeedEntry feed(int tool, int lane, int spool, float gpm = 0.0f) {
    FeedEntry f;
    f.tool = tool;
    f.lane = lane;
    f.spool_id = spool;
    f.grams_per_mm = gpm;
    return f;
}

/// The lane_status backend, fed status frames as the subscription delivers them.
struct LaneStatusFeed : AmsBackendLaneStatus {
    LaneStatusFeed() : AmsBackendLaneStatus(nullptr, nullptr) {}
    void feed(const json& status) {
        handle_status_update(json{{"params", json::array({status, 0.0})}});
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "filament accounting: a component that switches the active spool is left to it",
                 "[plugin_filament][lane_status]") {
    helix::test::RegisteredBackend<LaneStatusFeed> backend;
    backend->feed({{"lane_status",
                    {{"spec_version", "0.1"},
                     {"producer", {{"name", "acme"}}},
                     {"lanes", {"E1"}},
                     {"current_lane", "E1"}}}});
    backend->adopt_records({{"lane0",
                             {{"lss_version", "0.1"},
                              {"writer", "acme"},
                              {"lane", "0"},
                              {"lane_name", "E1"},
                              {"spool_id", 7}}}});
    REQUIRE(spool_to_activate(&*backend, 0) == 7);
    for (const char* source : {"lane_status", "lane_tags reader"}) {
        CAPTURE(source);
        backend->feed({{source, {{"switches_active_spool", true}}}});
        backend->feed({{source, json::object()}});
        CHECK(spool_to_activate(&*backend, 0) == 0);
        // A reconnect asks before the first status arrives, over the old lane.
        backend->on_connection_lost();
        CHECK(spool_to_activate(&*backend, 0) == 0);
        backend->feed({{source, {{"switches_active_spool", false}}}});
        CHECK(spool_to_activate(&*backend, 0) == 7);
    }
    // A whole snapshot of an object that no longer has the key takes its word back.
    backend->feed({{"lane_tags reader", {{"switches_active_spool", true}}}});
    AmsState::instance().drop_unstated_switchers({{"lane_tags reader", json::object()}});
    CHECK(spool_to_activate(&*backend, 0) == 7);
    // A rediscovery: an object still listed keeps its word, one gone hands switching back.
    backend->feed({{"lane_tags reader", {{"switches_active_spool", true}}}});
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"lane_tags reader"}));
    AmsState::instance().init_backend_from_hardware(hw, nullptr, nullptr);
    CHECK(spool_to_activate(&*backend, 0) == 0);
    hw.parse_objects(json::array({"extruder"}));
    AmsState::instance().init_backend_from_hardware(hw, nullptr, nullptr);
    CHECK(spool_to_activate(&*backend, 0) == 7);
}

TEST_CASE("filament accounting: ownership follows the shared case table", "[plugin_filament]") {
    const json table = cases()["ownership"];
    REQUIRE(table.size() >= 10);
    for (const json& row : table) {
        INFO(row["name"].get<std::string>());
        const ActiveSpoolOwner owner =
            active_spool_owner(row["spoolman"].get<bool>(), row["manages_active_spool"].get<bool>(),
                               row["printer_switches_active_spool"].get<bool>(),
                               row["macros_set_active_spool"].get<bool>(),
                               row.value("component_switches_active_spool", false));
        CHECK(std::string(active_spool_owner_name(owner)) == row["owner"].get<std::string>());
    }
}

TEST_CASE("filament accounting: status values become keys as the case table says",
          "[plugin_filament]") {
    const json table = cases()["keys"];
    REQUIRE_FALSE(table.empty());
    for (const json& row : table) {
        INFO(row["value"].dump());
        const std::string expected = row["key"].is_null() ? "" : row["key"].get<std::string>();
        CHECK(feed_signal_key(row["value"]) == expected);
    }
}

TEST_CASE("filament accounting: the switch rule follows the shared case table",
          "[plugin_filament]") {
    const json table = cases()["switch"];
    REQUIRE_FALSE(table.empty());
    for (const json& row : table) {
        INFO(row["name"].get<std::string>());
        FeedEntry f;
        const FeedEntry* fp = nullptr;
        if (!row["feed"].is_null()) {
            const json& id = row["feed"]["spool_id"];
            f.spool_id = id.is_null() ? 0 : id.get<int>();
            fp = &f;
        }
        const int active = row["active"].is_null() ? 0 : row["active"].get<int>();
        const std::vector<int> mapped = row["mapped"].get<std::vector<int>>();
        const SpoolSwitch got = decide_spool_switch(fp, active, mapped);
        const json& expect = row["expect"];
        if (expect.is_null()) {
            CHECK(got.action == SpoolSwitch::Action::None);
        } else if (expect["action"] == "set") {
            CHECK(got.action == SpoolSwitch::Action::Set);
            CHECK(got.spool_id == expect["spool_id"].get<int>());
        } else {
            CHECK(got.action == SpoolSwitch::Action::Clear);
        }
    }
}

TEST_CASE("filament accounting: the extruder signal leaves out shared extruders",
          "[plugin_filament]") {
    const std::vector<FeedEntry> feeds = {feed(0, -1, 11), feed(1, -1, 12), feed(2, 4, 13),
                                          feed(3, 5, 14)};
    auto sig = extruder_feed_signal({"extruder", "extruder1", "extruder2", "extruder2"}, feeds);
    REQUIRE(sig);
    CHECK(sig->object == "toolhead");
    CHECK(sig->path == std::vector<std::string>{"extruder"});
    REQUIRE(sig->values.size() == 2);
    CHECK(sig->values[0].first == "extruder");
    CHECK(sig->values[0].second.spool_id == 11);
    CHECK(sig->values[1].first == "extruder1");

    INFO("every tool on one extruder: nothing to tell them apart by");
    CHECK_FALSE(extruder_feed_signal({"extruder", "extruder"}, {feed(0, 0, 1), feed(1, 1, 2)}));
    CHECK_FALSE(extruder_feed_signal({"", ""}, {feed(0, 0, 1), feed(1, 1, 2)}));
}

TEST_CASE("filament accounting: a printer with two tools publishes each one's extruder",
          "[plugin_filament]") {
    lv_init_safe();
    ToolState& tools = ToolState::instance();
    tools.deinit_subjects();
    tools.init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1"}));
    tools.init_tools(hw);

    const auto signals = FilamentAccountingController::signals_now();
    tools.deinit_subjects();
    const auto toolhead = std::find_if(signals.begin(), signals.end(),
                                       [](const FeedSignal& s) { return s.object == "toolhead"; });
    REQUIRE(toolhead != signals.end());
    REQUIRE(toolhead->values.size() == 2);
    CHECK(toolhead->values[1].first == "extruder1");
    CHECK(toolhead->values[1].second.tool == 1);
}

TEST_CASE("filament accounting: the spool map record", "[plugin_filament][json]") {
    FeedSignal sig{"save_variables",
                   {"variables", "active_tool"},
                   {{"0", feed(0, 0, 21, 0.25f)}, {"1", feed(1, 1, 0)}}};
    FeedSignal bare{"toolhead", {"extruder"}, {}};

    const json first_values = {
        {"0", {{"tool", 0}, {"lane", 0}, {"spool_id", 21}, {"grams_per_mm", 0.25}}},
        {"1", {{"tool", 1}, {"lane", 1}, {"spool_id", nullptr}}}};
    const json first = {{"object", "save_variables"},
                        {"path", json::array({"variables", "active_tool"})},
                        {"values", first_values}};
    const json second = {
        {"object", "toolhead"}, {"path", json::array({"extruder"})}, {"values", json::object()}};
    CHECK(filament_spools_record(false, true, true, {sig, bare}) ==
          json{{"version", kFilamentSpoolsVersion},
               {"manages_active_spool", false},
               {"printer_switches_active_spool", true},
               {"macros_set_active_spool", true},
               {"component_switches_active_spool", false},
               {"signals", json::array({first, second})}});
    CHECK(filament_spools_record(true, false, false, {}) ==
          json{{"version", kFilamentSpoolsVersion},
               {"manages_active_spool", true},
               {"printer_switches_active_spool", false},
               {"macros_set_active_spool", false},
               {"component_switches_active_spool", false},
               {"signals", json::array()}});

    INFO("only the fallback's sender writes it, and only once it says something");
    CHECK(writes_filament_spools_record(FallbackSenderRole::Sender, {sig}));
    CHECK_FALSE(writes_filament_spools_record(FallbackSenderRole::Standby, {sig}));
    CHECK_FALSE(writes_filament_spools_record(FallbackSenderRole::Sender, {}));
}

TEST_CASE("filament accounting: tool-select macros", "[plugin_filament]") {
    CHECK(is_tool_select_macro("T0"));
    CHECK(is_tool_select_macro("T12"));
    CHECK_FALSE(is_tool_select_macro("T"));
    CHECK_FALSE(is_tool_select_macro("TOOL0"));
    CHECK_FALSE(is_tool_select_macro("T1A"));
    CHECK_FALSE(is_tool_select_macro("CHANGE_TOOL"));

    const std::vector<std::string> macros = {"PRINT_START", "T0", "T1", "TOOL_SETUP"};
    CHECK(
        tool_macros_set_active_spool(macros, [](const std::string& name) { return name == "T1"; }));
    INFO("a non-tool macro that sets the spool does not count");
    CHECK_FALSE(tool_macros_set_active_spool(
        macros, [](const std::string& name) { return name == "PRINT_START"; }));
}

TEST_CASE("filament accounting: a job's per-spool record", "[plugin_filament]") {
    const json reply = {
        {"job_id", "00002A"},
        {"enabled", true},
        {"record",
         {{"spools",
           json::array(
               {{{"tool", 0}, {"lane", 2}, {"spool_id", 7}, {"mm", 4180.2}, {"grams", 12.47}},
                {{"tool", nullptr},
                 {"lane", nullptr},
                 {"spool_id", nullptr},
                 {"mm", 950.0},
                 {"grams", nullptr}},
                "not a spool"})}}}};
    const auto usage = parse_filament_usage(reply);
    REQUIRE(usage.size() == 2);
    CHECK(usage[0].tool == 0);
    CHECK(usage[0].lane == 2);
    CHECK(usage[0].spool_id == 7);
    CHECK(usage[0].mm == Catch::Approx(4180.2));
    REQUIRE(usage[0].grams);
    CHECK(*usage[0].grams == Catch::Approx(12.47));
    CHECK(usage[1].tool == -1);
    CHECK(usage[1].lane == -1);
    CHECK(usage[1].spool_id == 0);
    CHECK_FALSE(usage[1].grams);

    INFO("a job the plugin did not count");
    CHECK(parse_filament_usage(json{{"record", nullptr}}).empty());
    CHECK(parse_filament_usage(json::object()).empty());
    CHECK(parse_filament_usage(json{{"record", {{"spools", "x"}}}}).empty());

    INFO("asked only of a plugin that reports the feature");
    CHECK(filament_usage_available(PluginFeatureState::Ready));
    CHECK(filament_usage_available(PluginFeatureState::Disabled));
    CHECK_FALSE(filament_usage_available(PluginFeatureState::Absent));
}

TEST_CASE("filament accounting: history lines name who fed what", "[plugin_filament]") {
    std::vector<SpoolUsage> usage(3);
    usage[0].tool = 0;
    usage[0].spool_id = 7;
    usage[0].mm = 4180.0;
    usage[0].grams = 12.47;
    usage[1].tool = 1;
    usage[1].spool_id = 9;
    usage[1].mm = 1530.0;
    usage[2].lane = 3;
    usage[2].mm = 200.0;
    const auto names = [](int id) {
        return id == 7 ? std::string("Polymaker PLA") : std::string();
    };
    const std::string text = describe_spool_usage(usage, names, ui::LaneNoun::Slot);
    CHECK(text ==
          "T0 · Polymaker PLA · 12 g\nT1 · Spool #9 · 1.5m\nSlot 4 · No spool linked · 200mm");
    INFO("a lane is named in the printer's own word for one");
    CHECK(describe_spool_usage({usage[2]}, names, ui::LaneNoun::Gate) ==
          "Gate 4 · No spool linked · 200mm");
    CHECK(describe_spool_usage({}, nullptr, ui::LaneNoun::Slot).empty());
}

TEST_CASE("filament accounting: no settings switch, a status line in the overview",
          "[plugin_filament]") {
    CHECK(std::none_of(kPluginSwitchFeatures.begin(), kPluginSwitchFeatures.end(),
                       [](const PluginSwitchFeature& f) {
                           return std::string(f.name) == kFilamentAccountingFeature;
                       }));

    PluginFeatureMap features;
    features[kFilamentAccountingFeature] = PluginFeatureEntry{1, true, true, {}, ""};
    const auto lines = plugin_feature_lines(features);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].home == PluginFeatureHome::None);
    CHECK(lines[0].label != kFilamentAccountingFeature);

    INFO("a printer without Moonraker's [spoolman] has nothing to switch: no line");
    features[kFilamentAccountingFeature] = PluginFeatureEntry{1, false, false, {}, "no_spoolman"};
    CHECK(plugin_feature_lines(features).empty());
}

TEST_CASE("filament accounting: who sets the spool for an explicit link of the loaded lane",
          "[plugin_filament]") {
    CHECK(app_sets_spool_on_edit(ActiveSpoolOwner::Helix, false));
    INFO("a backend that switches only on a load never sees the edit");
    CHECK(app_sets_spool_on_edit(ActiveSpoolOwner::Backend, false));
    INFO("one that takes the link itself (AFC) is left to it");
    CHECK_FALSE(app_sets_spool_on_edit(ActiveSpoolOwner::Backend, true));
    INFO("T<n> macros run only at the next tool change");
    CHECK(app_sets_spool_on_edit(ActiveSpoolOwner::Macros, false));
    INFO("firmware keeping its own assignment (SpoolLink) is left to it");
    CHECK_FALSE(app_sets_spool_on_edit(ActiveSpoolOwner::Printer, false));
    CHECK_FALSE(app_sets_spool_on_edit(ActiveSpoolOwner::NoSpoolman, false));
}

namespace {

/// The get_item reply that holds @p record under the opt-ins key.
json plugin_features_reply(const json& record) {
    return json{{"result",
                 {{"namespace", kPluginFeaturesNamespace},
                  {"key", kPluginFeaturesKey},
                  {"value", record}}}};
}

/// The controller against a fake Moonraker published as the app's.
struct OptInsFx : LVGLUITestFixture {
    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api{client, get_printer_state()};
    IMoonrakerAPI* previous_api = nullptr;
    std::unique_ptr<FilamentAccountingController> controller;

    OptInsFx() {
        previous_api = get_moonraker_api();
        set_moonraker_api(&api);
        controller = std::make_unique<FilamentAccountingController>();
    }
    ~OptInsFx() override {
        controller.reset();
        drain();
        set_moonraker_api(previous_api);
    }

    static void drain() {
        for (int i = 0; i < 5; ++i) {
            ui::UpdateQueue::instance().drain();
        }
    }

    void read(const json& record) {
        client.respond_to("server.database.get_item", plugin_features_reply(record));
        controller->read_opt_ins();
        drain();
    }

    FilamentAccountingSender sender() const {
        return controller->fallback_sender(PluginFeatureState::Absent, ActiveSpoolOwner::Helix,
                                           FallbackSenderRole::Sender);
    }
};

} // namespace

TEST_CASE_METHOD(OptInsFx, "filament accounting: the fallback acts only on a record it read",
                 "[plugin_filament]") {
    INFO("nothing read yet: no switching");
    CHECK(sender() == FilamentAccountingSender::None);

    MoonrakerError lost;
    lost.type = MoonrakerErrorType::TIMEOUT;
    client.fail_on("server.database.get_item", lost);
    controller->read_opt_ins();
    drain();
    INFO("a failed first read leaves it off");
    CHECK(sender() == FilamentAccountingSender::None);

    read(json::object());
    INFO("an empty record, read: on");
    CHECK(sender() == FilamentAccountingSender::App);

    read(json{{kFilamentAccountingFeature, false}});
    INFO("the user's false, read at the next job start: off");
    CHECK(sender() == FilamentAccountingSender::None);

    read(json::object());
    REQUIRE(sender() == FilamentAccountingSender::App);
    client.fail_on("server.database.get_item", lost);
    controller->read_opt_ins();
    drain();
    INFO("a failed read keeps the last good one");
    CHECK(sender() == FilamentAccountingSender::App);

    MoonrakerError missing;
    missing.code = 404;
    client.fail_on("server.database.get_item", missing);
    controller->read_opt_ins();
    drain();
    INFO("no record at all: on");
    CHECK(sender() == FilamentAccountingSender::App);
}

TEST_CASE_METHOD(OptInsFx,
                 "filament accounting: a job start and each plugin probe read the opt-ins",
                 "[plugin_filament]") {
    auto& print_active = get_printer_state().print_state();
    const auto job = [&](bool running) {
        lv_subject_set_int(print_active.get_print_active_subject(), running ? 1 : 0);
        drain();
    };
    const auto reads = [&] { return client.rpc_count("server.database.get_item"); };

    // Attaching hands the controller the idle printer's state.
    drain();
    INFO("no job running: nothing is read");
    CHECK(reads() == 0);

    client.respond_to("server.database.get_item",
                      plugin_features_reply(json{{kFilamentAccountingFeature, true}}));
    job(true);
    INFO("a job starts: the record is read");
    CHECK(sender() == FilamentAccountingSender::App);

    client.respond_to("server.database.get_item",
                      plugin_features_reply(json{{kFilamentAccountingFeature, false}}));
    job(false);
    INFO("the job ends: nothing is read, and the last read stands");
    CHECK(sender() == FilamentAccountingSender::App);
    CHECK(reads() == 1);

    // Every plugin probe reads the record as it is then.
    auto& status = get_printer_state().plugin_status_state();
    const auto probe = [&status, this](bool value) {
        client.respond_to("server.database.get_item",
                          plugin_features_reply(json{{kFilamentAccountingFeature, value}}));
        lv_subject_set_int(status.get_helix_plugin_probe_seq_subject(),
                           lv_subject_get_int(status.get_helix_plugin_probe_seq_subject()) + 1);
        drain();
    };
    probe(false);
    CHECK(sender() == FilamentAccountingSender::None);
    probe(true);
    CHECK(sender() == FilamentAccountingSender::App);
}

TEST_CASE_METHOD(OptInsFx, "filament accounting: a disconnect forgets the opt-ins read",
                 "[plugin_filament]") {
    auto& ps = get_printer_state();
    const auto link = [&](ConnectionState state) {
        ps.set_printer_connection_state(static_cast<int>(state), "");
        drain();
    };
    link(ConnectionState::CONNECTED);
    read(json{{kFilamentAccountingFeature, true}});
    REQUIRE(sender() == FilamentAccountingSender::App);

    link(ConnectionState::DISCONNECTED);
    INFO("the next connection's print reads the record again before the fallback acts");
    CHECK(sender() == FilamentAccountingSender::None);
}

namespace {

constexpr const char* kToolExtruders[] = {"extruder", "extruder1"};

/// A printer with two tools, each on its own extruder, whose lanes hold the
/// tools' spools: lane 0 maps to tool 0 with spool 11, lane 1 to tool 1 with
/// spool 12. Spoolman's active spool is 11 and tool 0 is mounted. The
/// controller is armed by a probe, which reads an opt-in record, and a job is
/// running. @p remote makes this a screen off the printer's host, where a
/// HelixScreen on the host announces itself.
struct ToolChangeFx : OptInsFx {
    helix::AmsBackendMock* backend = nullptr;

    explicit ToolChangeFx(bool remote) {
        auto& ps = get_printer_state();
        ToolState& tools = ToolState::instance();
        PrinterDiscovery hw;
        hw.parse_objects(json::array({"extruder", "extruder1"}));
        tools.init_tools(hw);
        mount(0);

        auto& ams = AmsState::instance();
        ams.clear_backends();
        auto m = std::make_unique<helix::AmsBackendMock>(4);
        backend = m.get();
        REQUIRE(ams.add_backend(std::move(m)) == 0);
        for (int slot : {0, 1}) {
            helix::SlotInfo lane = backend->get_slot_info(slot);
            lane.material = "PLA";
            lane.mapped_tool = slot;
            lane.spoolman_id = 11 + slot;
            helix::test::apply_edit(*backend, slot, lane);
        }
        // The tools print from their own extruders: the lanes only hold their spools.
        REQUIRE(tools.tools().size() == 2);
        REQUIRE(tools.tools()[1].backend_index == -1);
        const auto lane = ams.lane_feeding_tool(1);
        REQUIRE(lane.has_value());
        REQUIRE(lane->slot == 1);
        REQUIRE(lane->info.spoolman_id == 12);

        ps.capabilities_state().set_spoolman_available(true);
        ps.set_moonraker_is_remote(remote);
        // The opt-ins are on, and a HelixScreen on the printer's host was seen just now.
        client.respond_to("server.database.get_item", [](const json& params, const auto& ok,
                                                         const auto&) {
            const std::string key = json_util::safe_string(params, "key");
            if (key == kPluginFeaturesKey) {
                ok(plugin_features_reply(json{{kFilamentAccountingFeature, true}}));
            } else if (key == kLocalScreenPresenceKey) {
                ok(json{
                    {"result",
                     {{"namespace", kPluginFeaturesNamespace},
                      {"key", kLocalScreenPresenceKey},
                      {"value", json{{"seen_at", static_cast<int64_t>(std::time(nullptr))}}}}}});
            }
        });
        client.respond_to("server.spoolman.status",
                          json{{"result", {{"spoolman_connected", true}, {"spool_id", 11}}}});

        auto& status = ps.plugin_status_state();
        lv_subject_set_int(status.get_helix_plugin_probe_seq_subject(),
                           lv_subject_get_int(status.get_helix_plugin_probe_seq_subject()) + 1);
        lv_subject_set_int(ps.print_state().get_print_active_subject(), 1);
        drain();
        // What lets a tool change through to the switch: no plugin feature to
        // do it, nobody else owning the switch, the opt-in read, this screen sending.
        REQUIRE(ps.plugin_status_state().plugin_feature(kFilamentAccountingFeature,
                                                        kFilamentAccountingMinVersion) ==
                PluginFeatureState::Absent);
        REQUIRE(
            active_spool_owner_now(ps.is_spoolman_available(),
                                   FilamentAccountingController::backends_manage_active_spool()) ==
            ActiveSpoolOwner::Helix);
        REQUIRE(sender() == FilamentAccountingSender::App);
    }

    ~ToolChangeFx() override {
        controller.reset();
        AmsState::instance().clear_backends();
        drain();
        // The tools this case mounted are process-wide: the next case's fixture brings its own up.
        ToolState::instance().deinit_subjects();
        auto& ps = get_printer_state();
        ps.capabilities_state().set_spoolman_available(false);
        ps.clear_moonraker_locality();
    }

    void mount(int tool) {
        ToolState::instance().update_from_status(
            {{"toolhead", {{"extruder", kToolExtruders[tool]}}}});
        REQUIRE(ToolState::instance().active_tool_index() == tool);
    }

    /// Mount tool 1, and let the Spoolman replies and the deferred switch land.
    void change_to_tool_1() {
        mount(1);
        drain();
    }

    /// How often this screen asked whether a HelixScreen is on the printer's host.
    size_t presence_reads() const {
        return static_cast<size_t>(std::count_if(
            client.rpc_calls.begin(), client.rpc_calls.end(),
            [](const helix::test::FakeMoonrakerClient::RpcCall& call) {
                return call.method == "server.database.get_item" &&
                       json_util::safe_string(call.params, "key") == kLocalScreenPresenceKey;
            }));
    }
};

struct SenderFx : ToolChangeFx {
    SenderFx() : ToolChangeFx(/*remote=*/false) {}
};

struct StandbyFx : ToolChangeFx {
    StandbyFx() : ToolChangeFx(/*remote=*/true) {}
};

} // namespace

TEST_CASE_METHOD(SenderFx,
                 "filament accounting: the fallback's sender switches to the new tool's spool",
                 "[plugin_filament]") {
    change_to_tool_1();

    const auto* sent = client.last_rpc("server.spoolman.post_spool_id");
    REQUIRE(sent != nullptr);
    CHECK(json_util::safe_int(sent->params, "spool_id") == 12);
}

TEST_CASE_METHOD(
    StandbyFx,
    "filament accounting: a standby screen leaves the spool to the screen on the printer",
    "[plugin_filament]") {
    const size_t asked_before = presence_reads();
    change_to_tool_1();
    // The tool change got as far as asking who else is on the printer.
    REQUIRE(presence_reads() > asked_before);

    CHECK(client.rpc_count("server.spoolman.post_spool_id") == 0);
}

using moonraker_internal::parse_filament_weights;
using nlohmann::json;

// An empty result means "unknown", so the caller checks every tool. A 0.0 standing in for an
// entry that did not parse would read as "tool unused" and skip that tool's material checks.
TEST_CASE("parse_filament_weights reads every form the metadata takes",
          "[moonraker][metadata][weights][json_coercion][2208]") {
    const struct {
        const char* metadata;
        std::vector<double> want;
    } rows[] = {
        {R"({"filament_weights": [0.0, 0.0, 0.0, 12.5]})", {0, 0, 0, 12.5}},
        // Some Moonraker builds expose used-mm per tool here; only >0 or ==0 matters.
        {R"({"filament_used": [0.0, 0.0, 4123.5, 0.0]})", {0, 0, 4123.5, 0}},
        {R"({"filament_used": "0.0;0.0;0.0;12.5"})", {0, 0, 0, 12.5}},
        {R"({"filament_used": "0.0,0.0,0.0,12.5"})", {0, 0, 0, 12.5}},
        {R"({})", {}},
        {R"({"filament_weights": null})", {}},
        {R"({"filament_weights": [1.0, 2.0], "filament_used": [99.0, 99.0]})", {1, 2}},
        {R"({"filament_weights": ["12.5", "0", 3.25]})", {12.5, 0, 3.25}},
        {R"({"filament_used": ["0", "4123.5"]})", {0, 4123.5}},
        {R"({"filament_weights": [1.5, "garbage", 4.0]})", {}},
        {R"({"filament_weights": [1.5, null, 4.0]})", {}},
        {R"({"filament_used": ["12.5", "abc"]})", {}},
        {R"({"filament_used": ["12.5", "inf"]})", {}},
        {R"({"filament_used": "1.5,xyz,4.0"})", {}},
        {R"({"filament_used": "1.5,,4.0"})", {}},
        // Cura's filament_weights are the spool weight of every extruder in the profile, used
        // or not. Every other slicer's are the grams each extruder used.
        {R"({"slicer": "Cura", "filament_weights": [1000.0, 0.0, 1000.0]})", {}},
        {R"({"slicer": "OrcaSlicer", "filament_weights": [1000.0, 0.0, 1000.0]})", {1000, 0, 1000}},
    };
    for (const auto& row : rows) {
        INFO(row.metadata);
        CHECK(parse_filament_weights(json::parse(row.metadata)) == row.want);
    }
}
