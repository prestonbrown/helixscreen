// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "app_globals.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_types.h"
#include "notice.h"
#include "power_device_parse.h"
#include "power_device_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::parse_power_devices;

TEST_CASE_METHOD(LVGLTestFixture, "PowerDeviceState holds a subject per device in the last set",
                 "[power_device_state]") {
    auto& state = PowerDeviceState::instance();
    state.set_devices(
        {{"printer_psu", "gpio", "off", false}, {"chamber_light", "klipper_device", "on", true}});

    REQUIRE(state.device_names().size() == 2);
    CHECK(state.is_locked_while_printing("chamber_light"));
    CHECK_FALSE(state.is_locked_while_printing("printer_psu"));
    SubjectLifetime lt;
    REQUIRE(state.get_status_subject("printer_psu", lt) != nullptr);
    CHECK(lv_subject_get_int(state.get_status_subject("printer_psu", lt)) == 0); // off
    REQUIRE(state.get_status_subject("chamber_light", lt) != nullptr);
    CHECK(lv_subject_get_int(state.get_status_subject("chamber_light", lt)) == 1); // on
    CHECK(state.get_status_subject("nonexistent", lt) == nullptr);

    state.deinit_subjects();
    CHECK(state.device_names().empty());
    CHECK(state.get_status_subject("printer_psu", lt) == nullptr);
}

// `effective` is 0=off, 1=on, 2=locked. A locked device is typically the printer
// PSU, and cutting it mid-probe is as destructive as cutting it mid-layer, so a
// host-side pre-print block (print_stats still standby) locks it too.

namespace {

void drain_queue() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

int effective_status(PowerDeviceState& st, const char* name) {
    SubjectLifetime lt;
    lv_subject_t* s = st.get_status_subject(name, lt);
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "PowerDeviceState locks a flagged device while a job holds the machine",
                 "[power_device_state][preparing]") {
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    auto& state = PowerDeviceState::instance();
    // The print-state observer is registered once per process singleton, so tear
    // down for it to register against THIS PrinterState.
    state.deinit_subjects();
    // The lock is opt-in: a chamber light stays controllable throughout.
    state.set_devices({{"psu", "gpio", "on", true}, {"light", "gpio", "on", false}});
    helix::test::set_wire_state(ps, helix::PrintJobState::STANDBY);
    ps.print_state().reset_print_start_state();
    drain_queue();
    const auto check = [&](const char* when, int psu) {
        INFO(when);
        drain_queue();
        CHECK(effective_status(state, "psu") == psu);
        CHECK(effective_status(state, "light") == 1);
    };
    check("idle", 1);
    // A host-side block: the wire still says standby.
    ps.print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
    check("host-side pre-print", 2);
    // A latched lock would strand the PSU control for the rest of the session.
    ps.print_state().reset_print_start_state();
    check("block abandoned", 1);
    helix::test::set_wire_state(ps, helix::PrintJobState::PRINTING);
    check("printing", 2);
    helix::test::set_wire_state(ps, helix::PrintJobState::PAUSED);
    check("paused", 2);
    helix::test::set_wire_state(ps, helix::PrintJobState::COMPLETE);
    check("complete", 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "PowerDeviceState teardown detaches its print-lifecycle observer",
                 "[power_device_state][lifetime]") {
    // The print-lifecycle subject outlives this teardown, so an observer left
    // attached to it keeps calling back into a torn-down state and its context
    // is never freed. Repeated teardown/rediscovery must not accumulate them.
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    auto& state = PowerDeviceState::instance();
    state.deinit_subjects();

    lv_subject_t* lifecycle = ps.print_state().get_print_lifecycle_subject();
    REQUIRE(lifecycle != nullptr);
    const uint32_t baseline = lv_ll_get_len(&lifecycle->subs_ll);

    for (int cycle = 0; cycle < 3; ++cycle) {
        state.set_devices({{"psu", "gpio", "on", true}});
        drain_queue();
        REQUIRE(lv_ll_get_len(&lifecycle->subs_ll) == baseline + 1);

        state.deinit_subjects();
        CHECK(lv_ll_get_len(&lifecycle->subs_ll) == baseline);
    }
}

// Rediscovery after a Klipper restart
//
// notify_klippy_ready re-runs discovery, which calls set_devices() with the
// same list. Tiles subscribe to a device's subject once, at attach, and the
// home panel does not rebuild when its widget list is unchanged, so a device
// still present must keep the subject those tiles watch.

namespace {

class RediscoveryFixture : public LVGLTestFixture {
  public:
    RediscoveryFixture() {
        PowerDeviceState::instance().deinit_subjects();
        PowerDeviceState::instance().subscribe(api_);
    }
    ~RediscoveryFixture() override {
        PowerDeviceState::instance().unsubscribe(api_);
        drain_queue();
    }

    /// A notify_power_changed frame for @p device, delivered the way the
    /// WebSocket delivers it, then the deferred update run.
    void notify(const char* device, const char* status) {
        client_.dispatch_method_callback(
            "notify_power_changed",
            {{"method", "notify_power_changed"},
             {"params", nlohmann::json::array({{{"device", device}, {"status", status}}})}});
        drain_queue();
    }

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPIMock api_{client_, get_printer_state()};
};

/// Records every value an observer on a subject is told.
struct SeenValues {
    std::vector<int> values;
    static void cb(lv_observer_t* obs, lv_subject_t* subj) {
        static_cast<SeenValues*>(lv_observer_get_user_data(obs))
            ->values.push_back(lv_subject_get_int(subj));
    }
};

} // namespace

TEST_CASE_METHOD(RediscoveryFixture,
                 "PowerDeviceState: an observer keeps seeing changes after rediscovery",
                 "[power_device_state][rediscovery]") {
    auto& state = PowerDeviceState::instance();
    const std::vector<PowerDevice> devices = {{"printer_psu", "gpio", "off", false}};
    state.set_devices(devices);

    SubjectLifetime lt;
    lv_subject_t* subj = state.get_status_subject("printer_psu", lt);
    REQUIRE(subj != nullptr);
    SeenValues seen;
    lv_subject_add_observer(subj, SeenValues::cb, &seen);
    REQUIRE(seen.values == std::vector<int>{0});

    state.set_devices(devices);

    REQUIRE(lt);
    CHECK(*lt);
    SubjectLifetime again;
    CHECK(state.get_status_subject("printer_psu", again) == subj);

    notify("printer_psu", "on");
    CHECK(seen.values == std::vector<int>{0, 1});
    notify("printer_psu", "off");
    CHECK(seen.values == std::vector<int>{0, 1, 0});
    // The relay was switched on while Klipper was down.
    state.set_devices({{"printer_psu", "gpio", "on", false}});
    CHECK(seen.values == std::vector<int>{0, 1, 0, 1});
}

TEST_CASE_METHOD(RediscoveryFixture, "PowerDeviceState: rediscovery drops, keeps and adds devices",
                 "[power_device_state][rediscovery]") {
    auto& state = PowerDeviceState::instance();
    state.set_devices(
        {{"printer_psu", "gpio", "off", false}, {"chamber_light", "gpio", "on", false}});

    SubjectLifetime psu_lt;
    lv_subject_t* psu = state.get_status_subject("printer_psu", psu_lt);
    SubjectLifetime light_lt;
    REQUIRE(state.get_status_subject("chamber_light", light_lt) != nullptr);
    REQUIRE(light_lt);

    state.set_devices(
        {{"printer_psu", "gpio", "off", false}, {"chamber_heater", "gpio", "on", true}});

    // The vanished device's observers learn it is gone before its subject dies.
    CHECK_FALSE(*light_lt);
    SubjectLifetime probe;
    CHECK(state.get_status_subject("chamber_light", probe) == nullptr);
    CHECK(*psu_lt);
    CHECK(state.get_status_subject("printer_psu", probe) == psu);
    lv_subject_t* heater = state.get_status_subject("chamber_heater", probe);
    REQUIRE(heater != nullptr);
    CHECK(lv_subject_get_int(heater) == 1);
    CHECK(state.is_locked_while_printing("chamber_heater"));

    notify("chamber_light", "off"); // an update for the dropped device is ignored
    notify("printer_psu", "on");
    CHECK(lv_subject_get_int(psu) == 1);
    notify("chamber_heater", "off");
    CHECK(lv_subject_get_int(heater) == 0);
}

TEST_CASE_METHOD(
    RediscoveryFixture,
    "PowerDeviceState: a vanished device's subject lets go of its observers when dropped",
    "[power_device_state][rediscovery][2044]") {
    auto& state = PowerDeviceState::instance();
    state.set_devices({{"chamber_light", "gpio", "on", false}});
    SubjectLifetime light_lt;
    lv_subject_t* light = state.get_status_subject("chamber_light", light_lt);
    REQUIRE(light != nullptr);
    SeenValues seen;
    lv_observer_t* observer = lv_subject_add_observer(light, SeenValues::cb, &seen);
    REQUIRE(seen.values == std::vector<int>{1});

    state.set_devices({});

    CHECK_FALSE(*light_lt);
    // Before the update queue runs: an ObserverGuard reads a dead lifetime token
    // as "my observer is already freed".
    CHECK_FALSE(helix::subject_has_observer(light, observer));
}

TEST_CASE_METHOD(RediscoveryFixture,
                 "PowerDeviceState: teardown lets go of each subject's observers at once",
                 "[power_device_state][lifetime][2044]") {
    auto& state = PowerDeviceState::instance();
    state.set_devices({{"psu", "gpio", "on", false}});
    SubjectLifetime psu_lt;
    lv_subject_t* psu = state.get_status_subject("psu", psu_lt);
    REQUIRE(psu != nullptr);
    SeenValues seen;
    lv_observer_t* observer = lv_subject_add_observer(psu, SeenValues::cb, &seen);

    state.deinit_subjects();

    CHECK(state.device_names().empty());
    CHECK_FALSE(*psu_lt);
    CHECK_FALSE(helix::subject_has_observer(psu, observer));
}

TEST_CASE_METHOD(
    RediscoveryFixture,
    "PowerDeviceState: a device going off expects the disconnect before the frame ends",
    "[power_device_state][recovery]") {
    static int s_expected = 0;
    s_expected = 0;
    const auto previous = set_ui_request_handler(UiRequestKind::ExpectKlippyDisconnect,
                                                 [](const UiRequest&) { ++s_expected; });
    auto frame = [this](const char* status) {
        client_.dispatch_method_callback(
            "notify_power_changed",
            {{"method", "notify_power_changed"},
             {"params", nlohmann::json::array({{{"device", "psu"}, {"status", status}}})}});
    };

    frame("on");
    CHECK(s_expected == 0);
    frame("off");
    CHECK(s_expected == 1); // No drain: the klippy disconnect is judged on this same thread.

    drain_queue();
    set_ui_request_handler(UiRequestKind::ExpectKlippyDisconnect, previous);
}

TEST_CASE_METHOD(RediscoveryFixture, "A Klipper-bound device counts as off only when reported off",
                 "[power_device_state][power]") {
    auto& state = PowerDeviceState::instance();
    state.set_devices({PowerDevice{"printer", "gpio", "on", false}});
    state.set_klipper_bound_devices({"printer"});
    REQUIRE_FALSE(state.klipper_bound_device_off());

    notify("printer", "off");
    CHECK(state.klipper_bound_device_off());
    notify("printer", "error");
    CHECK_FALSE(state.klipper_bound_device_off());

    state.set_devices({PowerDevice{"printer", "gpio", "off", false}});
    CHECK(state.klipper_bound_device_off());
    state.set_devices({PowerDevice{"printer", "gpio", "error", false}});
    CHECK_FALSE(state.klipper_bound_device_off());

    state.set_devices({PowerDevice{"printer", "gpio", "off", false}});
    state.deinit_subjects();
    state.set_devices({PowerDevice{"printer", "gpio", "off", false}});
    CHECK_FALSE(state.klipper_bound_device_off());
}

using json = nlohmann::json;

// The parser MoonrakerAPI::get_power_devices() runs on every device_power reply
// (src/api/moonraker_api_power.cpp). Called directly rather than restated here,
// so a change to the shape rules cannot pass this file by.

TEST_CASE("Power device parsing reads each named array element", "[power][parsing][moonraker]") {
    // Moonraker returns devices as an array, not an object; the "device" field names
    // each one (prestonbrown/helixscreen#466).
    struct Row {
        const char* name;
        const char* reply;
        const char* devices; ///< "device|type|status|locked;" per parsed device
    };
    const Row rows[] = {
        {"named elements", R"({"result": {"devices": [
             {"device": "Printer", "status": "on", "type": "homeassistant",
              "locked_while_printing": true},
             {"device": "Automatic Power Off", "status": "off", "type": "klipper_device",
              "locked_while_printing": false}]}})",
         "Printer|homeassistant|on|1;Automatic Power Off|klipper_device|off|0;"},
        {"empty list", R"({"result": {"devices": []}})", ""},
        {"no name, or an empty one", R"({"result": {"devices": [
             {"device": "valid_device", "status": "on", "type": "gpio"},
             {"status": "off", "type": "gpio"},
             {"device": "", "status": "off", "type": "gpio"}]}})",
         "valid_device|gpio|on|0;"},
        {"no result", R"({"error": "not found"})", ""},
        // nlohmann's .value() throws on a null, which would lose every device in the reply.
        {"null fields", R"({"result": {"devices": [
             {"device": "printer", "status": null, "type": null, "locked_while_printing": null},
             {"device": "lamp", "status": "on", "type": "gpio"}]}})",
         "printer|unknown|off|0;lamp|gpio|on|0;"},
        // Iterating an object hands back keys, so devices would be named after them.
        {"object instead of a list",
         R"({"result": {"devices": {"printer": {"status": "on", "type": "gpio"}}}})", ""},
        {"elements that are not objects", R"({"result": {"devices": ["printer", 42, null,
             {"device": "lamp", "status": "on", "type": "gpio"}]}})",
         "lamp|gpio|on|0;"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::string got;
        for (const auto& d : parse_power_devices(json::parse(row.reply))) {
            got += d.device + "|" + d.type + "|" + d.status + "|" +
                   (d.locked_while_printing ? "1;" : "0;");
        }
        CHECK(got == row.devices);
    }
}

// bound_services from server.config (prestonbrown/helixscreen#2076)

TEST_CASE("Power devices bound to Klipper are read from server.config",
          "[power][parsing][moonraker]") {
    using helix::parse_klipper_bound_power_devices;
    using Names = std::vector<std::string>;

    SECTION("only sections naming a Klipper service count") {
        const json reply = json::parse(R"({"result": {"config": {
            "power": {},
            "power printer": {"bound_services": ["klipper"]},
            "power light": {"bound_services": ["crowsnest"]},
            "power spare": {"type": "gpio"},
            "power old": {"bound_service": "klipper"},
            "powerline": {"bound_services": ["klipper"]},
            "job_queue": {"bound_services": ["klipper"]}
        }}})");
        auto bound = parse_klipper_bound_power_devices(reply);
        std::sort(bound.begin(), bound.end());
        CHECK(bound == Names{"old", "printer"});
    }
    SECTION("malformed replies read as unbound") {
        for (const char* text :
             {R"({})", R"({"result": []})", R"({"result": {"config": 3}})",
              R"({"result": {"config": {"power a": {"bound_services": "klipper"}}}})",
              R"({"result": {"config": {"power a": {"bound_services": [1, null]}}}})",
              R"({"result": {"config": {"power a": 7}}})"}) {
            CAPTURE(text);
            CHECK(parse_klipper_bound_power_devices(json::parse(text)).empty());
        }
    }
    SECTION("service names") {
        using helix::is_klipper_service_name;
        CHECK(is_klipper_service_name("klipper"));
        CHECK(is_klipper_service_name("klipper.service"));
        CHECK(is_klipper_service_name("klipper-1"));
        CHECK(is_klipper_service_name("klipper-1.service"));
        CHECK_FALSE(is_klipper_service_name("klipper_mcu"));
        CHECK_FALSE(is_klipper_service_name("klipperscreen"));
        CHECK_FALSE(is_klipper_service_name("moonraker"));
        CHECK_FALSE(is_klipper_service_name(""));
    }
}
