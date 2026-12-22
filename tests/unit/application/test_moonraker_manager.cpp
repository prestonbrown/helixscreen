// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../fake_moonraker_client.h"
#include "../../test_helpers/moonraker_manager_test_access.h"
#include "moonraker_manager.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "runtime_config.h"

#include <fstream>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../../catch_amalgamated.hpp"

TEST_CASE("MoonrakerManager uses RuntimeConfig for mock decisions", "[application][config]") {
    const struct {
        bool test_mode, real_moonraker, real_files;
        bool mock_moonraker, test_files;
    } rows[] = {
        {false, false, false, false, false},
        {true, false, false, true, true},
        {true, true, false, false, true},
        {true, false, true, true, false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.test_mode, r.real_moonraker, r.real_files);
        RuntimeConfig config;
        config.test_mode = r.test_mode;
        config.use_real_moonraker = r.real_moonraker;
        config.use_real_files = r.real_files;
        CHECK(config.should_mock_moonraker() == r.mock_moonraker);
        CHECK(config.should_use_test_files() == r.test_files);
    }
}

#include "print_collector_arming.h"
#include "printer_state.h"

using namespace helix;

// PrinterDetector::auto_detect_and_save() keeps a saved printer type, so
// MoonrakerManager::init() settles it from HELIX_MOCK_PRINTER first.

#include "config.h"
#include "wizard_config_paths.h"

TEST_CASE("apply_mock_printer_identity settles the saved type", "[application][mock_printer]") {
    const struct {
        const char* saved;
        const char* persona;
        bool changed;
        const char* type_after;
    } rows[] = {
        {"Voron 2.4", "ad5m", true, ""}, // a detecting persona clears a stale type
        {"Voron 2.4", "k1max", true, "Creality K1 Max"},
        {"Voron 2.4", nullptr, false, "Voron 2.4"},
        {"Voron 2.4", "", false, "Voron 2.4"},
    };
    for (const auto& r : rows) {
        CAPTURE(r.saved, r.type_after);
        Config cfg;
        const std::string type_path = cfg.df() + helix::wizard::PRINTER_TYPE;
        cfg.set<std::string>(type_path, r.saved);
        CHECK(helix::apply_mock_printer_identity(cfg, r.persona) == r.changed);
        CHECK(cfg.get<std::string>(type_path, "x") == r.type_after);
    }
}

// A collector must not start on the boot-time edge into a print already under way,
// nor restart on a mid-print recovery: progress and print_duration say which it is.
TEST_CASE("should_start_print_collector arms on a fresh print only",
          "[application][print_start][regression]") {
    constexpr auto kStandby = PrintJobState::STANDBY;
    constexpr auto kPrinting = PrintJobState::PRINTING;
    constexpr auto kPaused = PrintJobState::PAUSED;
    constexpr auto kComplete = PrintJobState::COMPLETE;
    constexpr auto kCancelled = PrintJobState::CANCELLED;
    constexpr auto kError = PrintJobState::ERROR;
    const struct {
        const char* name;
        PrintJobState from, to;
        int progress;
        bool initial;
        int duration;
        bool starts;
    } rows[] = {
        {"fresh start at boot", kStandby, kPrinting, 0, true, 0, true},
        {"fresh start", kStandby, kPrinting, 0, false, 0, true},
        // Progress and duration stay stale in a terminal state after an app restart
        {"reprint of a completed job", kComplete, kPrinting, 100, true, 0, true},
        {"reprint of a canceled job", kCancelled, kPrinting, 57, true, 600, true},
        {"reprint after an error", kError, kPrinting, 42, true, 0, true},
        {"reprint through standby, stale progress", kStandby, kPrinting, 100, false, 0, true},
        {"stale duration off the boot edge", kStandby, kPrinting, 0, false, 9999, true},
        {"boot into a print, progress", kStandby, kPrinting, 1, true, 0, false},
        {"boot into a print, progress 100", kStandby, kPrinting, 100, true, 0, false},
        {"boot into a print, duration only", kStandby, kPrinting, 0, true, 1, false},
        // AFC error recovery goes PRINTING -> ERROR -> PRINTING in one job (#1042)
        {"error recovery mid-print", kError, kPrinting, 63, false, 10645, false},
        {"error before extrusion", kError, kPrinting, 0, false, 0, true},
        {"already printing", kPrinting, kPrinting, 0, false, 0, false},
        {"resume", kPaused, kPrinting, 0, false, 0, false},
        {"into paused", kStandby, kPaused, 0, false, 0, false},
        {"print ends", kPrinting, kComplete, 100, false, 0, false},
        {"standby to complete", kStandby, kComplete, 0, false, 0, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        CHECK(MoonrakerManager::should_start_print_collector(r.from, r.to, r.progress, r.initial,
                                                             r.duration) == r.starts);
    }
}

// print_duration goes positive while PRINT_START still heats and purges, so a
// printer that reports layers completes on the layer alone. A stale layer from the
// last print must not count before a 0 or an advance was seen.
TEST_CASE("should_complete_preprint waits for the first real layer",
          "[application][print_start][regression]") {
    const struct {
        const char* name;
        bool reports_layers;
        int layer;
        int duration;
        bool seen_zero;
        bool advanced;
        bool completes;
    } rows[] = {
        {"purging at layer 0", true, 0, 120, true, false, false},
        {"first layer", true, 1, 42, true, false, true},
        {"layer leads duration", true, 1, 0, true, false, true},
        {"stale layer, no zero yet", true, 250, 30, false, false, false},
        {"layer 1, no zero yet", true, 1, 0, false, false, false},
        {"zero never delivered, counter advanced", true, 8, 42, false, true, true},
        {"zero never delivered, no advance", true, 8, 42, false, false, false},
        {"advance below layer 1", true, 0, 600, false, true, false},
        {"no layer reports, extruding", false, 0, 3, false, false, true},
        {"no layer reports, not extruding", false, 0, 0, true, false, false},
        {"no layer reports, estimated layer", false, 2, 0, true, false, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        CHECK(MoonrakerManager::should_complete_preprint(r.reports_layers, r.layer, r.duration,
                                                         r.seen_zero, r.advanced) == r.completes);
    }
}

// Shutdown Observer Release Contract (generalized; original: issue #888)
// `Application::shutdown()` deinit's all PrinterState subjects via
// StaticSubjectRegistry::deinit_all() BEFORE destroying singletons that the
// Application owns directly (m_moonraker, etc.). Subject memory is freed at
// that point, so any ObserverGuard member whose dtor still calls
// lv_observer_delete() — i.e. any member its class's own shutdown() does not end
// with reset() (lifetime-token checked) or release() — segfaults during teardown.
//
// Originally this test covered just MoonrakerManager (issue #888 / bundle
// T7M2ZYPY). Generalized via the SHUTDOWN_OBSERVER_CLASSES table below: any
// class in the table is structurally checked for the same contract.
//
// **When to add a class to the table:** when the class is owned by
// Application as a unique_ptr that's destroyed AFTER
// StaticSubjectRegistry::deinit_all() in Application::shutdown() (search for
// the deinit_all() call to find the boundary), AND the class observes static
// PrinterState/AmsState subjects via ObserverGuard members. New singletons
// reset()'d *before* deinit_all() don't need this — their observers are
// removed cleanly while subjects are still alive.
//
// The test parses both header and impl. It catches the structural mistake
// of adding a new ObserverGuard member without a matching release() call,
// without needing to spin up the class's full dependency graph.

namespace {

std::string read_file(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return {};
    }
    std::stringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

std::set<std::string> extract_observer_guard_members(const std::string& header) {
    std::set<std::string> members;
    // Match: optional whitespace, "ObserverGuard" (with optional helix:: qual),
    // whitespace, identifier, ";". Captures m_-prefixed names and trailing-
    // underscore names so the contract works for both naming conventions.
    std::regex re(R"((?:helix::)?ObserverGuard\s+([A-Za-z][A-Za-z0-9_]*)\s*;)");
    auto begin = std::sregex_iterator(header.begin(), header.end(), re);
    auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it) {
        members.insert((*it)[1].str());
    }
    return members;
}

// Body of <ClassName>::<methodName>(), from the signature's opening brace to its
// match via a brace-balance state machine. Empty when the signature is not found.
// Nested lambdas are included, which is what callers parsing registration sites
// need — those live inside the discovery lambdas, not at statement level.
std::string extract_method_body(const std::string& impl, const std::string& class_name,
                                const std::string& method_name) {
    std::regex sig_re("(?:void|bool|int)\\s+" + class_name + "::" + method_name +
                      R"(\s*\([^)]*\)\s*(?:noexcept)?\s*\{)");
    std::smatch m;
    if (!std::regex_search(impl, m, sig_re)) {
        return {};
    }
    size_t start = m.position(0) + m.length(0);
    int depth = 1;
    size_t pos = start;
    while (pos < impl.size() && depth > 0) {
        if (impl[pos] == '{')
            ++depth;
        else if (impl[pos] == '}')
            --depth;
        ++pos;
    }
    return impl.substr(start, pos - start - 1);
}

std::set<std::string> extract_ended_members_in_method(const std::string& impl,
                                                      const std::string& class_name,
                                                      const std::string& method_name) {
    // Extract `member.release();` and `member.reset();` calls from the method body.
    std::string body = extract_method_body(impl, class_name, method_name);
    if (body.empty()) {
        return {};
    }

    std::set<std::string> released;
    std::regex rel_re(R"(([A-Za-z][A-Za-z0-9_]*)\.(?:release|reset)\s*\(\s*\)\s*;)");
    auto begin = std::sregex_iterator(body.begin(), body.end(), rel_re);
    auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it) {
        released.insert((*it)[1].str());
    }
    return released;
}

struct ShutdownObserverContract {
    std::string header_path;
    std::string impl_path;
    std::string class_name;
    std::string shutdown_method;
    int min_expected_members; // Sanity guard for the regex parser.
};

// Classes whose destructor runs AFTER StaticSubjectRegistry::deinit_all() in
// Application::shutdown(). Add new entries when the same risk pattern
// appears — see comment block above for criteria.
const std::vector<ShutdownObserverContract>& shutdown_observer_classes() {
    static const std::vector<ShutdownObserverContract> contracts = {
        {"include/moonraker_manager.h", "src/application/moonraker_manager.cpp", "MoonrakerManager",
         "shutdown",
         /*min_expected_members=*/6},
    };
    return contracts;
}

// A (method, handler) pair as written at a register/unregister_method_callback site.
using MethodHandler = std::pair<std::string, std::string>;

std::set<MethodHandler> extract_method_callback_pairs(const std::string& body, bool unregister) {
    // The \b keeps the register scan from also matching unregister_method_callback:
    // the 'n' preceding "register" there is a word character, so no boundary exists.
    std::regex re(std::string(unregister ? R"(\bunregister)" : R"(\bregister)") +
                  R"RX(_method_callback\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)")RX");
    std::set<MethodHandler> pairs;
    auto begin = std::sregex_iterator(body.begin(), body.end(), re);
    auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it) {
        pairs.insert({(*it)[1].str(), (*it)[2].str()});
    }
    return pairs;
}

// Method callbacks registered by name inside application.cpp whose body reaches a panel, a
// subject, or a manager-owned pointer that teardown destroys before it releases the
// MoonrakerClient. The shared PrinterSession::teardown_printer_scope() must drop these.
// Registration is not confined to setup_discovery_callbacks - layer_tracker and
// action_prompt_manager install from GcodeResponseRouting::attach - so the registration scan below
// covers both files.
//
// Subscriptions owned by a feature's attach()/detach() pair are not listed: their
// registration lives in the feature, and tests/unit/test_discovery_attach_detach.cpp proves
// detach() leaves nothing behind. detach_calls_required_in_teardown() below pins that the
// teardown calls each one.
const std::vector<MethodHandler>& handlers_requiring_teardown() {
    static const std::vector<MethodHandler> handlers = {
        {"notify_gcode_response", "layer_tracker"},
        {"notify_gcode_response", "action_prompt_manager"},
    };
    return handlers;
}

// The detach half of every attach()/detach() pair discovery installs.
const std::vector<std::string>& detach_calls_required_in_teardown() {
    static const std::vector<std::string> calls = {
        "TimelapseState::instance().detach(",
        "UpdateChecker::instance().detach(",
        "detach_print_hours(",
        "spoolman_sync::detach(",
    };
    return calls;
}

} // namespace

TEST_CASE("Shutdown observer contract — every ObserverGuard member is ended in shutdown",
          "[application][shutdown][regression]") {
    for (const auto& c : shutdown_observer_classes()) {
        DYNAMIC_SECTION(c.class_name << "::" << c.shutdown_method) {
            auto header = read_file(c.header_path);
            auto impl = read_file(c.impl_path);
            REQUIRE_FALSE(header.empty());
            REQUIRE_FALSE(impl.empty());

            auto members = extract_observer_guard_members(header);
            INFO("Header: " << c.header_path);
            REQUIRE(static_cast<int>(members.size()) >= c.min_expected_members);

            auto released = extract_ended_members_in_method(impl, c.class_name, c.shutdown_method);
            INFO("Impl: " << c.impl_path << " method: " << c.shutdown_method);
            REQUIRE_FALSE(released.empty());

            for (const auto& member : members) {
                INFO("ObserverGuard `" << member << "` declared in " << c.header_path
                                       << " must be reset() or release()d in " << c.class_name
                                       << "::" << c.shutdown_method
                                       << "(). Subjects are deinit'd before this class's "
                                          "destructor runs; ending each guard here, with its "
                                          "subject's lifetime token, keeps the destructor off "
                                          "freed observers (issue #888 family).");
                REQUIRE(released.count(member) == 1);
            }
        }
    }
}

TEST_CASE("Method callbacks are unregistered by the shared teardown",
          "[application][shutdown][regression]") {
    // The unit is the (method, handler) pair, not the method. notify_history_changed
    // carries AboutOverlay_print_hours alongside PrintHistoryManager's own handler,
    // released by that manager's destructor, so the method appearing in an unregister
    // call is no evidence that a particular handler is released. notify_gcode_response
    // is the same shape: action_prompt_manager and layer_tracker are independent.
    //
    // Registration re-runs on every reconnect, and on the printer-switch path on a
    // fresh client. MoonrakerClient::register_method_callback inserts into a std::map
    // keyed by handler name, and std::map::insert does not overwrite, so a repeat is a
    // no-op rather than a second live handler.
    //
    // Neither teardown path can be driven at runtime (see application_test_access.h),
    // so this is a source-level contract in the same shape as the ObserverGuard release
    // contract above.
    const std::string impl = read_file("src/application/application_shutdown.cpp");
    REQUIRE_FALSE(impl.empty());

    const std::string session_impl = read_file("src/application/printer_session.cpp");
    REQUIRE_FALSE(session_impl.empty());
    const std::string tear_down =
        extract_method_body(session_impl, "PrinterSession", "tear_down_printer_state");
    const std::string shutdown = extract_method_body(impl, "Application", "shutdown");
    const std::string scope =
        extract_method_body(session_impl, "PrinterSession", "teardown_printer_scope");
    REQUIRE_FALSE(tear_down.empty());
    REQUIRE_FALSE(shutdown.empty());
    REQUIRE_FALSE(scope.empty());

    // Both paths run the one ordered teardown, so one body holds every unregister.
    CHECK(tear_down.find("teardown_printer_scope(TeardownScope::PrinterSwitch)") !=
          std::string::npos);
    CHECK(shutdown.find("TeardownScope::ProcessExit") != std::string::npos);

    // The G-code response handlers register and unregister inside GcodeResponseRouting;
    // the teardown must call both of its detach halves.
    const std::string routing = read_file("src/application/gcode_response_routing.cpp");
    REQUIRE_FALSE(routing.empty());
    const std::string detach_handlers =
        extract_method_body(routing, "GcodeResponseRouting", "detach_handlers");
    REQUIRE_FALSE(detach_handlers.empty());
    CHECK(scope.find("m_routing.detach_handlers(") != std::string::npos);
    CHECK(scope.find("m_routing.release_routers()") != std::string::npos);
    // The standalone dryers' G-code sender holds the api the teardown is about to destroy.
    CHECK(scope.find("StandaloneDryerRegistry::instance().reset_printer_scope()") !=
          std::string::npos);

    // Registration sites are spread across setup_discovery_callbacks and
    // GcodeResponseRouting::attach, so scan whole translation units rather than one body.
    auto registered = extract_method_callback_pairs(session_impl, /*unregister=*/false);
    registered.merge(extract_method_callback_pairs(routing, /*unregister=*/false));
    auto dropped = extract_method_callback_pairs(scope, /*unregister=*/true);
    dropped.merge(extract_method_callback_pairs(detach_handlers, /*unregister=*/true));

    // Guard the parser: a regex matching nothing would satisfy every check below.
    REQUIRE(registered.size() >= handlers_requiring_teardown().size());
    REQUIRE_FALSE(dropped.empty());

    for (const auto& call : detach_calls_required_in_teardown()) {
        DYNAMIC_SECTION("teardown calls " << call) {
            CHECK(scope.find(call) != std::string::npos);
        }
    }

    for (const auto& handler : handlers_requiring_teardown()) {
        DYNAMIC_SECTION(handler.first << " / " << handler.second) {
            {
                INFO(
                    "Not registered in application.cpp or gcode_response_routing.cpp. The table in "
                    "handlers_requiring_teardown() is stale.");
                CHECK(registered.count(handler) == 1);
            }
            {
                INFO("teardown_printer_scope must unregister this handler. "
                     "StaticPanelRegistry::destroy_all() and StaticSubjectRegistry::"
                     "deinit_all() both run before the client is released.");
                CHECK(dropped.count(handler) == 1);
            }
        }
    }
}

TEST_CASE("A printer switch freezes the UpdateQueue before it disconnects the client",
          "[application][shutdown][regression]") {
    // Work the WebSocket thread enqueues after the disconnect must be buffered and then
    // discarded by update_queue_shutdown(), not run after the objects it touches are gone.
    // Teardown cannot be driven at runtime (see application_test_access.h), so this is a
    // source-level contract.
    const std::string impl = read_file("src/application/printer_session.cpp");
    const std::string scope = extract_method_body(impl, "PrinterSession", "teardown_printer_scope");
    REQUIRE_FALSE(scope.empty());
    const auto freeze = scope.find("queue_freeze.emplace(");
    const auto disconnect = scope.find("client()->disconnect()");
    const auto drain = scope.find("helix::ui::update_queue_shutdown();");
    REQUIRE(freeze != std::string::npos);
    REQUIRE(disconnect != std::string::npos);
    REQUIRE(drain != std::string::npos);
    CHECK(freeze < disconnect);
    CHECK(disconnect < drain);
}

TEST_CASE("A printer switch tears static subjects down with the switch scope",
          "[application][shutdown][subjects][regression]") {
    // A switch rebuilds printer state without re-running boot-time registration, so the
    // registry must be told which teardown this is or it drops entries nothing restores.
    // Teardown cannot be driven at runtime (see application_test_access.h), so this is a
    // source-level contract.
    const std::string impl = read_file("src/application/printer_session.cpp");
    const std::string scope = extract_method_body(impl, "PrinterSession", "teardown_printer_scope");
    REQUIRE_FALSE(scope.empty());
    const auto call = scope.find("StaticSubjectRegistry::instance().deinit_all(");
    REQUIRE(call != std::string::npos);
    const std::string args = scope.substr(call, scope.find(';', call) - call);
    CHECK(args.find("StaticSubjectRegistry::Scope::PrinterSwitch") != std::string::npos);
    CHECK(args.find("StaticSubjectRegistry::Scope::ProcessExit") != std::string::npos);
}

// The collector is armed at COMMIT, so each way out of the preparing window has its
// own stop rule. Left armed, it reads a hand-run G28 as a pre-print phase and
// raises "Preparing Print" over the controls.
TEST_CASE("The print collector stops once no print is coming",
          "[application][print_start][preparing][2054][print_start_collector]") {
    using M = MoonrakerManager;
    constexpr auto kStandby = PrintJobState::STANDBY;
    constexpr auto kPrinting = PrintJobState::PRINTING;
    constexpr auto kPaused = PrintJobState::PAUSED;
    constexpr auto kComplete = PrintJobState::COMPLETE;
    constexpr auto kCancelled = PrintJobState::CANCELLED;
    constexpr auto kError = PrintJobState::ERROR;
    const struct {
        const char* name;
        bool stops;
        bool expected;
    } rows[] = {
        // print_state observer: (state, has a preparing job, printer-announced start)
        {"standby hop with a job", M::should_stop_print_collector(kStandby, true), false},
        {"complete with a job", M::should_stop_print_collector(kComplete, true), false},
        {"standby, no job", M::should_stop_print_collector(kStandby, false), true},
        {"canceled, no job", M::should_stop_print_collector(kCancelled, false), true},
        {"printing", M::should_stop_print_collector(kPrinting, false), false},
        {"paused", M::should_stop_print_collector(kPaused, false), false},
        {"announced, standby hop", M::should_stop_print_collector(kStandby, false, true), false},
        {"announced, canceled", M::should_stop_print_collector(kCancelled, false, true), true},
        {"announced, error", M::should_stop_print_collector(kError, false, true), true},
        {"announced, complete", M::should_stop_print_collector(kComplete, false, true), true},
        // Klippy state: (state, armed by a printer announcement). A shutdown can
        // leave print_stats at PAUSED, which the observer above spares.
        {"shutdown", M::should_stop_collector_on_klippy_state(KlippyState::SHUTDOWN), true},
        {"error", M::should_stop_collector_on_klippy_state(KlippyState::ERROR), true},
        {"ready", M::should_stop_collector_on_klippy_state(KlippyState::READY), false},
        {"startup", M::should_stop_collector_on_klippy_state(KlippyState::STARTUP), false},
        {"announced, restart", M::should_stop_collector_on_klippy_state(KlippyState::STARTUP, true),
         true},
        {"announced, shutdown",
         M::should_stop_collector_on_klippy_state(KlippyState::SHUTDOWN, true), true},
        {"announced, ready", M::should_stop_collector_on_klippy_state(KlippyState::READY, true),
         false},
        // Retiring a preparing job: (state the wire is left in)
        {"retired into printing", M::should_stop_collector_on_retirement(kPrinting), false},
        {"retired into paused", M::should_stop_collector_on_retirement(kPaused), false},
        {"retired at standby", M::should_stop_collector_on_retirement(kStandby), true},
        {"retired at complete", M::should_stop_collector_on_retirement(kComplete), true},
        {"retired at canceled", M::should_stop_collector_on_retirement(kCancelled), true},
        {"retired at error", M::should_stop_collector_on_retirement(kError), true},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        CHECK(r.stops == r.expected);
    }
}

// The cases above call should_start_print_collector() as a function. These drive
// the print-state observer of a real manager, the only signal of a print another
// client started.

#include "ams_state.h"
#include "app_globals.h"
#include "application_test_fixture.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "print_start_collector.h"
#include "print_start_phase.h"
#include "spoolman_manager.h"

namespace {

class ManagerCollectorArmingFixture : public ApplicationTestFixture {
  public:
    ManagerCollectorArmingFixture() {
        // The global PrinterState the observer registers on; park it in
        // STANDBY so the write below is a real no-job -> PRINTING edge.
        auto& ps = get_printer_state();
        ps.init_subjects(false);
        lv_subject_set_int(ps.print_state().get_print_state_enum_subject(),
                           static_cast<int>(PrintJobState::STANDBY));

        REQUIRE(mgr.init(config(), nullptr));
        mgr.init_print_start_collector();
    }

    ~ManagerCollectorArmingFixture() override {
        mgr.shutdown();
        // create_api() handed this manager's API to app_globals and three
        // singletons; null them so nothing later in the binary dereferences
        // the freed instance.
        set_moonraker_api(nullptr);
        AmsState::instance().set_moonraker_api(nullptr);
        FilamentSensorManager::instance().set_moonraker_api(nullptr);
        SpoolmanManager::instance().set_api(nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    MoonrakerManager mgr;
};

} // namespace

TEST_CASE_METHOD(ManagerCollectorArmingFixture, "shutdown clears the global client it installed",
                 "[application][moonraker_manager]") {
    REQUIRE(get_moonraker_client() != nullptr);
    mgr.shutdown();
    CHECK(get_moonraker_client() == nullptr);
}

TEST_CASE_METHOD(ManagerCollectorArmingFixture,
                 "shutdown drops the stop-reason tracker before the client it taps",
                 "[application][moonraker_manager][stop_reason]") {
    // The tracker unregisters from its client when destroyed; outliving shutdown
    // would make that call on the freed client.
    mgr.init_print_stop_reason();
    REQUIRE(helix::MoonrakerManagerTestAccess::tracks_stop_reason(mgr));
    mgr.shutdown();
    CHECK_FALSE(helix::MoonrakerManagerTestAccess::tracks_stop_reason(mgr));
}

TEST_CASE_METHOD(ManagerCollectorArmingFixture,
                 "print-state observer arms the collector off IDLE on a printer-edge start",
                 "[application][print_start]") {
    auto& ps = get_printer_state();
    auto* phase_subject = ps.print_state().get_print_start_phase_subject();
    REQUIRE(lv_subject_get_int(phase_subject) == static_cast<int>(PrintStartPhase::IDLE));
    REQUIRE_FALSE(ps.print_state().is_in_print_start());

    // A print started from another frontend: only print_stats moves.
    lv_subject_set_int(ps.print_state().get_print_state_enum_subject(),
                       static_cast<int>(PrintJobState::PRINTING));
    helix::ui::UpdateQueue::instance().drain();

    // The collector started and published its first phase (deferred through
    // the UpdateQueue, hence the drain above): the phase left IDLE, which is
    // what is_in_print_start() reads.
    CHECK(mgr.print_start_collector()->is_active());
    CHECK(lv_subject_get_int(phase_subject) != static_cast<int>(PrintStartPhase::IDLE));
    CHECK(ps.print_state().is_in_print_start());
}

TEST_CASE_METHOD(ManagerCollectorArmingFixture,
                 "a homed_axes change reaches the armed collector without a timer tick",
                 "[application][print_start]") {
    auto& ps = get_printer_state();
    lv_subject_set_string(ps.motion_state().get_homed_axes_subject(), "");
    auto collector = mgr.print_start_collector();
    collector->start();
    collector->enable_fallbacks();
    // The active flag a phase past INITIALIZING needs to publish.
    lv_subject_set_int(ps.print_state().get_print_active_subject(), 1);
    helix::ui::UpdateQueue::instance().drain();

    // A cold G28 moves no heater target; only homed_axes changes.
    lv_subject_set_string(ps.motion_state().get_homed_axes_subject(), "xy");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(ps.print_state().get_print_start_phase_subject()) ==
          static_cast<int>(PrintStartPhase::HOMING));
    collector->stop();
}

TEST_CASE_METHOD(ManagerCollectorArmingFixture,
                 "a printer switch re-arms the boot-join suppression on the new collector only",
                 "[application][print_start][regression]") {
    auto& print = get_printer_state().print_state();
    auto set = [](lv_subject_t* subject, int value) {
        lv_subject_set_int(subject, value);
        helix::ui::UpdateQueue::instance().drain();
    };
    auto* state = print.get_print_state_enum_subject();
    // Printer A: a normal start consumes the initial transition, then the print ends.
    set(state, static_cast<int>(PrintJobState::PRINTING));
    const auto first = mgr.print_start_collector();
    REQUIRE(first->is_active());
    set(state, static_cast<int>(PrintJobState::COMPLETE));
    set(state, static_cast<int>(PrintJobState::STANDBY));
    REQUIRE_FALSE(first->is_active());

    // Printer B is already 60% through a job: suppressed, as on a cold boot into it.
    mgr.init_print_start_collector();
    const auto second = mgr.print_start_collector();
    REQUIRE(second != first);
    set(print.get_print_progress_subject(), 60);
    set(print.get_print_duration_subject(), 4200);
    set(state, static_cast<int>(PrintJobState::PRINTING));
    CHECK_FALSE(second->is_active());

    // Its next print arms the new collector; nothing still drives the old one.
    set(state, static_cast<int>(PrintJobState::COMPLETE));
    set(print.get_print_progress_subject(), 0);
    set(print.get_print_duration_subject(), 0);
    set(state, static_cast<int>(PrintJobState::PRINTING));
    CHECK(second->is_active());
    CHECK_FALSE(first->is_active());
    second->stop();
}

TEST_CASE("MoonrakerManager takes back a connection a connection test made its own",
          "[application][moonraker_manager][reconnect]") {
    MoonrakerManager manager;
    auto fake = std::make_unique<helix::test::FakeMoonrakerClient>();
    helix::test::FakeMoonrakerClient* client = fake.get();
    helix::MoonrakerManagerTestAccess::install_client(manager, std::move(fake));
    REQUIRE(manager.connect("ws://127.0.0.1:7125/websocket", "http://127.0.0.1:7125") == 0);

    // The setup wizard's connection test, as WizardConnectionStep::connect_confirmed makes it.
    bool test_callback_ran = false;
    REQUIRE(client->connect(
                "ws://127.0.0.1:7125/websocket",
                [&test_callback_ran]() { test_callback_ran = true; }, []() {}) == 0);
    client->set_auto_reconnect(false);
    client->set_connection_timeout(3000);

    manager.reclaim_connection();
    client->discover_calls = 0;

    // notify_klippy_ready after a FIRMWARE_RESTART runs the stored on_connected (#2320).
    REQUIRE(client->fire_connected());
    CHECK(client->discover_calls == 1);
    CHECK_FALSE(test_callback_ran);
    CHECK(client->auto_reconnect);
    // The session's dial timeout, not the connection test's 3 s.
    CHECK(client->connection_timeout_ms == 10000);
}

TEST_CASE("MoonrakerManager redials a test connection that closed before it took it back",
          "[application][moonraker_manager][reconnect]") {
    MoonrakerManager manager;
    auto fake = std::make_unique<helix::test::FakeMoonrakerClient>();
    helix::test::FakeMoonrakerClient* client = fake.get();
    helix::MoonrakerManagerTestAccess::install_client(manager, std::move(fake));
    REQUIRE(manager.connect("ws://127.0.0.1:7125/websocket", "http://127.0.0.1:7125") == 0);
    const auto state = GENERATE(helix::ConnectionState::DISCONNECTED,
                                helix::ConnectionState::FAILED, helix::ConnectionState::CONNECTED);
    client->connection_state = state;

    manager.reclaim_connection();

    CHECK(client->force_reconnect_calls == (state == helix::ConnectionState::CONNECTED ? 0 : 1));
}
