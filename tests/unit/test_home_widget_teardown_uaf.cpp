// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_home_widget_teardown_uaf.cpp
 * @brief Home-panel widgets must not touch their tile trees after those trees are deleted
 *
 * The home-panel C++ widgets (NozzleTempsWidget, ToolSwitcherWidget,
 * ThermistorWidget) cache raw pointers — row labels, the tile root,
 * carousel page labels — guarded only by their AsyncLifetimeGuard tokens,
 * which expire in detach(). detach() runs on every CURRENT deletion path
 * before the tree is condemned, but a raw lv_obj_delete() of the home page
 * container (screen teardown) gives the widget no call at all: the tokens
 * stay live, the pointers dangle, and the next UpdateQueue drain runs
 * queued observer applies against freed widgets.
 *
 * Field shape: a debug bundle (v0.99.117, Snapmaker U1, four toolheads +
 * AFC) aborted with "malloc(): invalid size (unsorted)" — a write into
 * freed heap bracketed by two audits to the home-panel widget fan-out.
 *
 * Same hole PowerPanel and PrintStatusPanel had (#776 family), closed with
 * an LV_EVENT_DELETE hook on the tree root that drops the cached pointers
 * and expires the guard. These tests pin that contract per widget family:
 * populate, delete the page tree, then drain.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/nozzle_temps_test_access.h"
#include "../test_helpers/thermistor_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "panel_widget.h"
#include "panel_widget_manager.h"
#include "printer_print_state.h"
#include "printer_temperature_state.h"
#if HELIX_HAS_CAMERA
#include "../test_helpers/camera_widget_test_access.h"
#include "src/ui/panel_widgets/camera_widget.h"
#endif
#include "../test_helpers/network_widget_test_access.h"
#include "../test_helpers/print_stats_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/shutdown_widget_test_access.h"
#include "../test_helpers/tool_switcher_test_access.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/network_model.h"
#include "src/ui/panel_widgets/network_widget.h"
#include "src/ui/panel_widgets/nozzle_temps_widget.h"
#include "src/ui/panel_widgets/print_stats_widget.h"
#include "src/ui/panel_widgets/shutdown_widget.h"
#include "src/ui/panel_widgets/thermistor_widget.h"
#include "src/ui/panel_widgets/tool_switcher_widget.h"
#include "temperature_sensor_manager.h"
#include "tool_state.h"

#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::UpdateQueue;

namespace {

constexpr const char* kThermistorSensorA = "temperature_sensor helix_teardown_a";
constexpr const char* kThermistorSensorB = "temperature_sensor helix_teardown_b";

/// LVGLUITestFixture does not own ToolState's subjects, and the tests below
/// seed it (tool_switcher needs tools to publish; nozzle_temps needs the
/// extruder mapping). Clear it on the way out or later test files in the same
/// binary inherit stale tools (same trap as test_widget_size_tool_switcher.cpp).
struct HomeWidgetTeardownFixture : LVGLUITestFixture {
    ~HomeWidgetTeardownFixture() override {
        ToolState::instance().deinit_subjects();
        UpdateQueue::instance().drain_until_empty();
    }

    /// A stand-in for the home panel's widget-page container. Raw-deleting it
    /// is how a screen teardown frees the tiles: no detach(), no panel call,
    /// only LVGL's own delete events.
    lv_obj_t* make_page() {
        lv_obj_t* page = lv_obj_create(test_screen());
        lv_obj_set_size(page, 800, 600);
        return page;
    }

    /// The widget's real XML tile, the object PanelWidgetManager hands to
    /// attach() in production.
    lv_obj_t* make_tile(lv_obj_t* parent, const char* component) {
        auto* tile = static_cast<lv_obj_t*>(lv_xml_create(parent, component, nullptr));
        REQUIRE(tile != nullptr);
        return tile;
    }
};

/// Is the widget's delete hook still installed on @p obj for @p widget?
///
/// Reaches into LVGL's event list rather than inferring from behaviour: the
/// point is that the hook must be gone *before* anything can fire it, and a
/// behavioural probe would have to trigger the very use-after-free under test.
/// Same probe as test_print_status_teardown_uaf.cpp.
bool delete_hook_installed(lv_obj_t* obj, const void* widget) {
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc != nullptr && lv_event_dsc_get_user_data(dsc) == widget) {
            return true;
        }
    }
    return false;
}

/// One extruder ("T0" -> "extruder") plus the bed — the real mock printer's
/// topology (same seeding as test_widget_size_nozzle_temps.cpp).
void configure_one_extruder(PrinterState& state) {
    state.temperature_state().init_extruders({"extruder"});

    ToolState::instance().deinit_subjects();
    ToolState::instance().init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
    ToolState::instance().init_tools(hw);
}

/// n tools ("T0".."Tn-1") via the AMS-topology path — the simplest way to get
/// an arbitrary tool count without going through PrinterDiscovery/JSON (same
/// seeding as test_widget_size_tool_switcher.cpp).
void configure_tools(int count, int active_index = 0) {
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);

    ToolTopology topo;
    topo.tool_count = count;
    topo.active_tool = active_index;
    ts.set_ams_topology(topo);
}

} // namespace

// NozzleTempsWidget

TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "nozzle_temps drops its row pointers with the tree, under a queued temp apply",
                 "[nozzle_temps][teardown][uaf]") {
    configure_one_extruder(state());

    auto widget = std::make_unique<NozzleTempsWidget>("nozzle_temps", state());
    lv_obj_t* page = make_page();
    widget->attach(make_tile(page, "panel_widget_nozzle_temps"), test_screen());
    UpdateQueue::instance().drain();

    // The tree must have actually populated the pointers under test, or the
    // null checks below would pass for the wrong reason.
    REQUIRE(NozzleTempsTestAccess::row_count(*widget) == 1);
    REQUIRE(NozzleTempsTestAccess::row_temp_label(*widget, 0) != nullptr);
    REQUIRE(NozzleTempsTestAccess::row_target_label(*widget, 0) != nullptr);
    REQUIRE(NozzleTempsTestAccess::bed_temp_label(*widget) != nullptr);

    // An extruder-temp change fires the row's observer synchronously; the
    // handler body is queued, and the tree dies under it.
    lv_subject_t* temp = state().temperature_state().get_extruder_temp_subject("extruder");
    REQUIRE(temp != nullptr);
    lv_subject_set_int(temp, 2450);
    lv_obj_delete(page);

    CHECK(NozzleTempsTestAccess::row_temp_label(*widget, 0) == nullptr);
    CHECK(NozzleTempsTestAccess::row_target_label(*widget, 0) == nullptr);
    CHECK(NozzleTempsTestAccess::bed_temp_label(*widget) == nullptr);
    CHECK(NozzleTempsTestAccess::bed_icon(*widget) == nullptr);
    UpdateQueue::instance().drain();
    CHECK(NozzleTempsTestAccess::row_temp_label(*widget, 0) == nullptr);
}

// ToolSwitcherWidget

namespace {

/// Attach a ToolSwitcherWidget to its real XML tile on a page container and
/// publish its heads. detach() is NOT called: the page is raw-deleted underneath a
/// live, attached widget, the shape detach() never covers.
struct AttachedToolSwitcher {
    HomeWidgetTeardownFixture& fixture;
    std::unique_ptr<ToolSwitcherWidget> widget =
        std::make_unique<ToolSwitcherWidget>("tool_switcher", fixture.state());
    lv_obj_t* page = fixture.make_page();
    lv_obj_t* tile = nullptr;

    explicit AttachedToolSwitcher(HomeWidgetTeardownFixture& f) : fixture(f) {
        tile = fixture.make_tile(page, "panel_widget_tool_switcher");
        widget->attach(tile, fixture.test_screen());
        UpdateQueue::instance().drain();

        // A rail-sized tile, so every publish path has run once.
        lv_obj_set_size(tile, 400, 400);
        lv_obj_update_layout(tile);
        widget->on_size_changed(2, 2, 400, 400);
        UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "tool_switcher drops its tile root when the page tree is deleted raw",
                 "[tool_switcher][teardown][uaf]") {
    configure_tools(3);
    AttachedToolSwitcher attached(*this);
    REQUIRE(ToolSwitcherTestAccess::tile_root(*attached.widget) == attached.tile);

    lv_obj_delete(attached.page);

    CHECK(ToolSwitcherTestAccess::tile_root(*attached.widget) == nullptr);
}

TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "tool_switcher queued print-gating publish survives a drain after the tree dies",
                 "[tool_switcher][teardown][uaf]") {
    configure_tools(3);
    AttachedToolSwitcher attached(*this);

    // A print-lifecycle transition fires print_state_observer_; its handler
    // is queued.
    lv_subject_t* lifecycle = state().print_state().get_print_lifecycle_subject();
    REQUIRE(lifecycle != nullptr);
    lv_subject_set_int(lifecycle, static_cast<int>(PrintState::Printing));

    // Tree dies while the handler is still queued: the expired token turns it
    // into a no-op.
    lv_obj_delete(attached.page);
    UpdateQueue::instance().drain();

    CHECK(ToolSwitcherTestAccess::tile_root(*attached.widget) == nullptr);
}

// ThermistorWidget

TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "thermistor queued temp apply survives a drain after the tree dies",
                 "[thermistor][teardown][uaf]") {
    helix::sensors::TemperatureSensorManager::instance().discover(
        helix::test::discovery_of({kThermistorSensorA}));

    auto widget = std::make_unique<ThermistorWidget>("thermistor");
    widget->set_config({{"sensors", std::vector<std::string>{kThermistorSensorA}}});
    lv_obj_t* page = make_page();
    widget->attach(make_tile(page, "panel_widget_thermistor"), test_screen());
    UpdateQueue::instance().drain();

    // The sensor's temp subject fires temp_observer_ synchronously; the handler
    // (on_temp_changed) is queued.
    lv_subject_t* subject =
        helix::sensors::TemperatureSensorManager::instance().get_temp_subject(kThermistorSensorA);
    REQUIRE(subject != nullptr);
    lv_subject_set_int(subject, 425);

    // Tree dies while the handler is still queued: the drained handler must
    // touch nothing in the freed tree.
    lv_obj_delete(page);
    UpdateQueue::instance().drain();

    // The tree's delete expired the queued handler, so the reading never landed.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "thermistor_thermistor_temp")) != 425);
}

// Carousel mode caches per-page label pointers (carousel_pages_). The pages
// are reparented into the carousel's scroll container by
// ui_carousel_add_item(), so they die with the tile tree like every other
// cached pointer.
TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "thermistor drops carousel page labels when the page tree is deleted raw",
                 "[thermistor][teardown][uaf][carousel]") {
    helix::sensors::TemperatureSensorManager::instance().discover(
        helix::test::discovery_of({kThermistorSensorA, kThermistorSensorB}));

    auto widget = std::make_unique<ThermistorWidget>("thermistor");
    widget->set_config(
        {{"sensors", std::vector<std::string>{kThermistorSensorA, kThermistorSensorB}},
         {"display_mode", "carousel"}});
    lv_obj_t* page = make_page();
    widget->attach(make_tile(page, "panel_widget_thermistor_carousel"), test_screen());
    UpdateQueue::instance().drain();

    REQUIRE(ThermistorTestAccess::carousel_page_count(*widget) == 2);
    REQUIRE(ThermistorTestAccess::carousel_temp_label(*widget, 0) != nullptr);
    REQUIRE(ThermistorTestAccess::carousel_name_label(*widget, 1) != nullptr);

    lv_obj_delete(page);

    CHECK(ThermistorTestAccess::carousel_temp_label(*widget, 0) == nullptr);
    CHECK(ThermistorTestAccess::carousel_temp_label(*widget, 1) == nullptr);
    CHECK(ThermistorTestAccess::carousel_name_label(*widget, 0) == nullptr);
    CHECK(ThermistorTestAccess::carousel_name_label(*widget, 1) == nullptr);
}

// CameraWidget
//
// CameraWidget is the only one of these widgets that deliberately does not
// expire its guard on detach: the MJPEG stream keeps running across a
// detach->reattach gap, and the frame callbacks stay safe purely because
// camera_image_ is null in between. That makes the pointer drop load-bearing
// rather than defensive - a raw lv_obj_delete() of the page tree calls no
// detach(), and without the hook the stream's next frame (10-30 per second)
// writes lv_image_set_src() into a freed lv_image.

#if HELIX_HAS_CAMERA

namespace {

/// Attach a CameraWidget to its real XML tile on a page container, with no
/// webcam configured so nothing ever opens a socket.
struct AttachedCamera {
    HomeWidgetTeardownFixture& fixture;
    std::unique_ptr<helix::CameraWidget> widget = std::make_unique<CameraWidget>("camera");
    lv_obj_t* page = nullptr;
    lv_obj_t* tile = nullptr;

    explicit AttachedCamera(HomeWidgetTeardownFixture& f) : fixture(f) {
        PanelWidgetManager::instance().init_widget_subjects();
        page = fixture.make_page();
        tile = fixture.make_tile(page, "panel_widget_camera");
        widget->attach(tile, fixture.test_screen());
        UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "camera drops its cached tile pointers when the page tree is deleted raw",
                 "[camera][teardown][uaf]") {
    AttachedCamera attached(*this);

    // The tile must have actually populated the pointers under test, or the
    // null checks below would pass for the wrong reason.
    REQUIRE(helix::CameraWidgetTestAccess::camera_image(*attached.widget) != nullptr);

    // No detach(): the widget hears only on_hooked_root_deleted().
    lv_obj_delete(attached.page);

    CHECK(helix::CameraWidgetTestAccess::camera_image(*attached.widget) == nullptr);
    CHECK(helix::CameraWidgetTestAccess::widget_obj(*attached.widget) == nullptr);
}

// The camera's divergence from the other three home widgets, pinned so nobody
// "tidies" it by copying their lifetime_.invalidate() in here. A token
// the running CameraStream captured at start_stream() compares its snapshot
// against the guard's generation counter, so an invalidate() drops every
// subsequent frame for the life of that stream - and the fullscreen overlay is
// a child of the screen, not of the tile, so a page-container delete leaves a
// fullscreen view running that would freeze.
TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "camera keeps its stream lifetime valid across a raw tile delete",
                 "[camera][teardown][uaf]") {
    AttachedCamera attached(*this);

    helix::LifetimeToken token = helix::CameraWidgetTestAccess::stream_token(*attached.widget);
    REQUIRE_FALSE(token.expired());

    lv_obj_delete(attached.page);

    CHECK_FALSE(token.expired());
}

// The fullscreen overlay is a child of the screen, not the tile, and a screen
// teardown erases its NavigationManager close callback without running it. The
// frame deferral prefers fullscreen_image_ over the tile image, and the
// destructor deletes fullscreen_overlay_, so both must drop with the overlay
// (#1430).
TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "camera drops its fullscreen pointers when the overlay is deleted raw",
                 "[camera][teardown][uaf]") {
    using helix::CameraWidgetTestAccess;
    AttachedCamera attached(*this);

    CameraWidgetTestAccess::show_fullscreen_overlay(*attached.widget);
    UpdateQueue::instance().drain();
    lv_obj_t* overlay = CameraWidgetTestAccess::fullscreen_overlay(*attached.widget);
    REQUIRE(overlay != nullptr);
    REQUIRE(CameraWidgetTestAccess::fullscreen_image(*attached.widget) != nullptr);
    REQUIRE(attached.widget->has_overlay_open());

    lv_obj_delete(overlay);
    UpdateQueue::instance().drain();

    CHECK(CameraWidgetTestAccess::fullscreen_overlay(*attached.widget) == nullptr);
    CHECK(CameraWidgetTestAccess::fullscreen_image(*attached.widget) == nullptr);
    CHECK_FALSE(attached.widget->has_overlay_open());

    // The single-owner slot is free again: a second overlay opens, connecting
    // even though the last view drew frames.
    lv_subject_t* connecting = lv_xml_get_subject(nullptr, "camera_fullscreen_connecting");
    REQUIRE(connecting != nullptr);
    lv_subject_set_int(connecting, 0);
    CameraWidgetTestAccess::show_fullscreen_overlay(*attached.widget);
    UpdateQueue::instance().drain();
    lv_obj_t* reopened = CameraWidgetTestAccess::fullscreen_overlay(*attached.widget);
    REQUIRE(reopened != nullptr);
    lv_obj_t* spinner = lv_obj_find_by_name(reopened, "fullscreen_spinner");
    REQUIRE(spinner != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(spinner));

    // detach() deletes the live overlay and nothing else.
    attached.widget.reset();
    UpdateQueue::instance().drain();
    SUCCEED("widget destroyed after a raw overlay delete without touching freed memory");
}

#endif // HELIX_HAS_CAMERA

// Tables over widgets
//
// PrintStatsWidget, ShutdownWidget and NetworkWidget cache their root: detach() calls
// lv_obj_set_user_data(widget_obj_, nullptr), so a root that outlives its object writes
// into freed memory on the next teardown.

namespace {

/// The widget @p kind, with what it needs to populate a tile.
std::unique_ptr<PanelWidget> make_widget(const std::string& kind, PrinterState& state,
                                         std::optional<ScopedRuntimeConfig>& wifi_mock) {
    if (kind == "nozzle_temps") {
        configure_one_extruder(state);
        return std::make_unique<NozzleTempsWidget>("nozzle_temps", state);
    }
    if (kind == "tool_switcher") {
        configure_tools(3);
        return std::make_unique<ToolSwitcherWidget>("tool_switcher", state);
    }
    if (kind == "thermistor") {
        helix::sensors::TemperatureSensorManager::instance().discover(
            helix::test::discovery_of({kThermistorSensorA}));
        auto widget = std::make_unique<ThermistorWidget>("thermistor");
        widget->set_config({{"sensors", std::vector<std::string>{kThermistorSensorA}}});
        return widget;
    }
#if HELIX_HAS_CAMERA
    if (kind == "camera") {
        PanelWidgetManager::instance().init_widget_subjects();
        return std::make_unique<CameraWidget>("camera"); // no webcam: no socket
    }
#endif
    if (kind == "print_stats") {
        return std::make_unique<PrintStatsWidget>("print_stats");
    }
    if (kind == "shutdown") {
        return std::make_unique<ShutdownWidget>("shutdown", nullptr);
    }
    REQUIRE(kind == "network");
    // With test_mode off, attach() builds the real WiFi backend, whose worker probes
    // this machine's network on a thread nothing joins.
    wifi_mock.emplace();
    get_runtime_config()->test_mode = true;
    get_runtime_config()->use_real_wifi = false;
    return std::make_unique<NetworkWidget>("network");
}

/// Sizes a tool switcher's tile as a rail, so every publish path has run once.
void publish_rail(PanelWidget& widget, lv_obj_t* tile, const std::string& kind) {
    if (kind != "tool_switcher") {
        return;
    }
    lv_obj_set_size(tile, 400, 400);
    lv_obj_update_layout(tile);
    widget.on_size_changed(2, 2, 400, 400);
    UpdateQueue::instance().drain();
}

} // namespace

// PanelWidget instances can be destroyed while their tile tree is still alive (the
// manager drops non-reused instances; app shutdown destroys panels before lv_deinit()).
// A delete hook the destructor left installed then calls into freed memory.
TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "a widget destroyed before its tree uninstalls its delete hook",
                 "[nozzle_temps][tool_switcher][thermistor][camera][print_stats][shutdown]"
                 "[network_widget][teardown][uaf]") {
    const std::string kind =
        GENERATE(as<std::string>{}, "nozzle_temps", "tool_switcher", "thermistor",
#if HELIX_HAS_CAMERA
                 "camera",
#endif
                 "print_stats", "shutdown", "network");
    CAPTURE(kind);
    std::optional<ScopedRuntimeConfig> wifi_mock;
    auto widget = make_widget(kind, state(), wifi_mock);
    lv_obj_t* tile = make_tile(make_page(), ("panel_widget_" + kind).c_str());
    widget->attach(tile, test_screen());
    UpdateQueue::instance().drain();
    publish_rail(*widget, tile, kind);

    // Without the hook installed, its absence below would prove nothing.
    REQUIRE(delete_hook_installed(tile, widget.get()));

    const void* dead = widget.get();
    widget.reset();
    CHECK_FALSE(delete_hook_installed(tile, dead));

    lv_obj_delete(tile);
    UpdateQueue::instance().drain();
    SUCCEED("tile torn down after the widget without touching freed memory");
}

// PanelWidgetManager recycles instances across rebuilds: attach() reuses the C++ object
// for a fresh tile while the replaced tile is condemned. That late delete must not
// blank the successor's cached pointers.
TEST_CASE_METHOD(HomeWidgetTeardownFixture, "a widget ignores a replaced root's late delete event",
                 "[nozzle_temps][tool_switcher][camera][teardown][uaf]") {
    const std::string kind = GENERATE(as<std::string>{}, "nozzle_temps", "tool_switcher"
#if HELIX_HAS_CAMERA
                                      ,
                                      "camera"
#endif
    );
    CAPTURE(kind);
    std::optional<ScopedRuntimeConfig> wifi_mock;
    auto widget = make_widget(kind, state(), wifi_mock);
    lv_obj_t* page = make_page();
    auto attach_tile = [&]() {
        lv_obj_t* tile = make_tile(page, ("panel_widget_" + kind).c_str());
        widget->attach(tile, test_screen());
        UpdateQueue::instance().drain();
        publish_rail(*widget, tile, kind);
        return tile;
    };
    lv_obj_t* old_tile = attach_tile();
    lv_obj_t* new_tile = attach_tile();

    auto check_live = [&]() {
        if (kind == "nozzle_temps") {
            auto& nozzle = static_cast<NozzleTempsWidget&>(*widget);
            CHECK(NozzleTempsTestAccess::row_temp_label(nozzle, 0) != nullptr);
            CHECK(NozzleTempsTestAccess::bed_temp_label(nozzle) != nullptr);
        } else if (kind == "tool_switcher") {
            auto& switcher = static_cast<ToolSwitcherWidget&>(*widget);
            CHECK(ToolSwitcherTestAccess::tile_root(switcher) == new_tile);
        }
#if HELIX_HAS_CAMERA
        else {
            auto& camera = static_cast<CameraWidget&>(*widget);
            CHECK(CameraWidgetTestAccess::camera_image(camera) != nullptr);
        }
#endif
    };
    check_live();

    lv_obj_delete(old_tile);
    UpdateQueue::instance().drain();
    check_live();
}

TEST_CASE_METHOD(HomeWidgetTeardownFixture,
                 "a widget drops its cached root when the page tree is deleted raw",
                 "[print_stats][shutdown][network_widget][teardown][uaf]") {
    const std::string kind = GENERATE(as<std::string>{}, "print_stats", "shutdown", "network");
    CAPTURE(kind);
    std::optional<ScopedRuntimeConfig> wifi_mock;
    auto widget = make_widget(kind, state(), wifi_mock);
    lv_obj_t* page = make_page();
    lv_obj_t* tile = make_tile(page, ("panel_widget_" + kind).c_str());
    widget->attach(tile, test_screen());
    UpdateQueue::instance().drain();

    auto check_root = [&](lv_obj_t* root, lv_obj_t* screen) {
        if (kind == "print_stats") {
            auto& stats = static_cast<PrintStatsWidget&>(*widget);
            CHECK(PrintStatsTestAccess::widget_obj(stats) == root);
            CHECK(PrintStatsTestAccess::parent_screen(stats) == screen);
        } else if (kind == "shutdown") {
            auto& shutdown = static_cast<ShutdownWidget&>(*widget);
            CHECK(ShutdownWidgetTestAccess::widget_obj(shutdown) == root);
            CHECK(ShutdownWidgetTestAccess::parent_screen(shutdown) == screen);
        } else {
            auto& network = static_cast<NetworkWidget&>(*widget);
            CHECK(NetworkWidgetTestAccess::widget_obj(network) == root);
            CHECK(NetworkWidgetTestAccess::parent_screen(network) == screen);
        }
    };
    // Or the null reads below would prove nothing.
    check_root(tile, test_screen());

    lv_obj_delete(page);
    UpdateQueue::instance().drain();

    check_root(nullptr, nullptr);
    // The network widget's poll timer holds the widget, which outlives the tree here:
    // nothing may still be polling.
    if (kind == "network") {
        CHECK(network_model::poll_timer() == nullptr);
    }

    // The path that would have written into the freed tile.
    widget->detach();
    SUCCEED("detach after a raw page delete touched no freed memory");
}
