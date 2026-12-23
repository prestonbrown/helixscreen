// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_manager.cpp
 * @brief DisplayManager's presets, input devices, rotation and teardown
 */

#include "app_constants.h"
#include "application_test_fixture.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "lib/lvgl/src/indev/lv_indev_private.h"
#include "lib/lvgl/src/misc/lv_timer_private.h"
#include "runtime_config.h"
#include "test_helpers/config_test_access.h"
#include "test_helpers/display_manager_test_access.h"
#include "test_helpers/scoped_board.h"
#include "test_helpers/scoped_env.h"

#include <filesystem>
#include <fstream>

#include "../../catch_amalgamated.hpp"
#include "hv/json.hpp"

TEST_CASE("DisplayManager destructor is safe when not initialized", "[application][display]") {
    // Create and immediately destroy - should not crash
    {
        DisplayManager mgr;
        // A default-constructed manager owns no display, so its destructor's
        // shutdown() must take the uninitialized path.
        REQUIRE_FALSE(mgr.is_initialized());
    }

    // Multiple instances
    {
        DisplayManager mgr1;
        DisplayManager mgr2;
        // Neither may claim initialization off the back of the other - the
        // display handle is per-instance, not process-global state.
        REQUIRE_FALSE(mgr1.is_initialized());
        REQUIRE_FALSE(mgr2.is_initialized());
        // Both destructors call shutdown()
    }
}

static std::string get_project_root() {
    namespace fs = std::filesystem;
    fs::path src(__FILE__);
    if (src.is_relative()) {
        src = fs::current_path() / src;
    }
    return src.parent_path().parent_path().parent_path().parent_path().string();
}

// Points HELIX_DATA_DIR at the project root for one test, so find_readable()
// locates the seed configs.
struct DataDirGuard {
    std::string saved_;
    bool had_ = false;
    DataDirGuard() {
        if (const char* p = std::getenv("HELIX_DATA_DIR")) {
            saved_ = p;
            had_ = true;
        }
        setenv("HELIX_DATA_DIR", get_project_root().c_str(), 1);
    }
    ~DataDirGuard() {
        if (had_) {
            setenv("HELIX_DATA_DIR", saved_.c_str(), 1);
        } else {
            unsetenv("HELIX_DATA_DIR");
        }
    }
};

TEST_CASE("presets carry the display sleep settings their panels need",
          "[application][display][ad5x][cc1][ad5m]") {
    DataDirGuard data_dir_guard;
    struct Row {
        const char* preset;
        const char* key;
        nlohmann::json want; // null: left unset, so the default applies
    };
    const Row rows[] = {
        // The enable/disable ioctls break the AD5X's wake; hardware blank turns
        // its backlight off instead (#431).
        {"ad5x", "backlight_enable_ioctl", false},
        {"ad5x", "hardware_blank", 1},
        {"ad5x", "sleep_backlight_off", true},
        {"cc1", "backlight_enable_ioctl", false},
        {"cc1", "hardware_blank", 0},
        {"cc1", "sleep_backlight_off", false},
        {"ad5m", "sleep_backlight_off", nullptr},
    };
    for (const Row& row : rows) {
        CAPTURE(row.preset, row.key);
        std::ifstream f(helix::find_readable(std::string("presets/") + row.preset + ".json"));
        REQUIRE(f.is_open());
        const auto preset = nlohmann::json::parse(f, nullptr, false);
        REQUIRE(preset.is_object());
        const auto display = preset.value("display", nlohmann::json::object());
        CHECK(display.value(row.key, nlohmann::json()) == row.want);
    }
}

// Indev Delete Watch (unplug / lv_deinit safety)

namespace {

/// Creates a real (non-mocked) lv_indev_t via lv_indev_create(), so deleting
/// it fires the same LV_EVENT_DELETE a real evdev/libinput device's own
/// ENODEV self-delete does.
class MockPointerBackend : public DisplayBackend {
  public:
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, [](lv_indev_t*, lv_indev_data_t* data) {
            data->state = LV_INDEV_STATE_RELEASED;
        });
        return indev;
    }
    lv_indev_t* create_input_keyboard() override {
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(indev, [](lv_indev_t*, lv_indev_data_t* data) {
            data->state = LV_INDEV_STATE_RELEASED;
        });
        return indev;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::SDL;
    }
    const char* name() const override {
        return "MockPointerBackend";
    }
    bool is_available() const override {
        return true;
    }
};

/// A DRM backend with no rotation plane, so any non-zero rotation asks for the
/// fbdev fallback.
class MockDrmPointerBackend : public MockPointerBackend {
  public:
    DisplayBackendType type() const override {
        return DisplayBackendType::DRM;
    }
    bool supports_hardware_rotation(lv_display_rotation_t) const override {
        return false;
    }
};

} // namespace

TEST_CASE_METHOD(ApplicationTestFixture,
                 "The DRM-to-fbdev fallback refuses once input devices exist",
                 "[application][display][indev][rotation]") {
    DisplayManager mgr;
    DisplayManagerTestAccess::set_backend(mgr, std::make_unique<MockDrmPointerBackend>());
    DisplayManagerTestAccess::create_input_devices(mgr);
    REQUIRE(mgr.pointer_input() != nullptr);
    const DisplayBackend* backend = mgr.backend();

    CHECK_FALSE(DisplayManagerTestAccess::try_drm_to_fbdev_fallback(mgr, LV_DISPLAY_ROTATION_90));
    // The swap would free the backend the live devices read through.
    CHECK(mgr.backend() == backend);
    CHECK(mgr.pointer_input() != nullptr);

    lv_indev_delete(mgr.pointer_input());
    if (mgr.keyboard_input()) {
        lv_indev_delete(mgr.keyboard_input());
    }
}

TEST_CASE_METHOD(ApplicationTestFixture,
                 "DisplayManager clears its own input devices when LVGL deletes them",
                 "[application][display][indev]") {
    DisplayManager mgr;
    DisplayManagerTestAccess::set_backend(mgr, std::make_unique<MockPointerBackend>());

    // init()'s own input path, so these are init()'s watches.
    DisplayManagerTestAccess::create_input_devices(mgr);
    REQUIRE(mgr.pointer_input() != nullptr);
    REQUIRE(mgr.keyboard_input() != nullptr);

    // lv_evdev deletes its own device when a read fails, as it does on unplug.
    lv_indev_delete(mgr.pointer_input());
    CHECK(mgr.pointer_input() == nullptr);
    lv_indev_delete(mgr.keyboard_input());
    CHECK(mgr.keyboard_input() == nullptr);
}

namespace {

/// A DRM backend whose touch panel can come back after LVGL deleted it, or
/// enumerates only after startup, as a USB controller does (#2069).
class ReopeningPointerBackend : public MockDrmPointerBackend {
  public:
    explicit ReopeningPointerBackend(bool absent_at_start = false)
        : absent_at_start_(absent_at_start) {}

    lv_indev_t* create_input_pointer() override {
        if (absent_at_start_ && !device_present) {
            return nullptr;
        }
        return MockDrmPointerBackend::create_input_pointer();
    }
    lv_indev_t* reopen_input_pointer() override {
        ++reopen_calls;
        return device_present ? MockDrmPointerBackend::create_input_pointer() : nullptr;
    }
    bool can_reopen_input_pointer() const override {
        return true;
    }

    bool device_present = false;
    int reopen_calls = 0;

  private:
    bool absent_at_start_;
};

} // namespace

TEST_CASE_METHOD(ApplicationTestFixture,
                 "DisplayManager adopts a pointer that comes back or appears after startup",
                 "[application][display][indev][2069]") {
    const bool absent_at_start = GENERATE(false, true);
    CAPTURE(absent_at_start);

    DisplayManager mgr;
    auto backend_owner = std::make_unique<ReopeningPointerBackend>(absent_at_start);
    ReopeningPointerBackend* backend = backend_owner.get();
    DisplayManagerTestAccess::set_backend(mgr, std::move(backend_owner));
    DisplayManagerTestAccess::create_input_devices(mgr);
    if (!absent_at_start) {
        REQUIRE(mgr.pointer_input() != nullptr);
        CHECK_FALSE(DisplayManagerTestAccess::pointer_reopen_pending(mgr));
        // lv_evdev deletes its own device when the controller drops off the bus.
        lv_indev_delete(mgr.pointer_input());
    }
    REQUIRE(mgr.pointer_input() == nullptr);
    REQUIRE(DisplayManagerTestAccess::pointer_reopen_pending(mgr));

    // Still enumerating: the retry keeps going.
    DisplayManagerTestAccess::run_pointer_reopen_tick(mgr);
    CHECK(backend->reopen_calls == 1);
    CHECK(mgr.pointer_input() == nullptr);
    CHECK(DisplayManagerTestAccess::pointer_reopen_pending(mgr));

    backend->device_present = true;
    DisplayManagerTestAccess::run_pointer_reopen_tick(mgr);
    CHECK(backend->reopen_calls == 2);
    lv_indev_t* reopened = mgr.pointer_input();
    REQUIRE(reopened != nullptr);
    CHECK_FALSE(DisplayManagerTestAccess::pointer_reopen_pending(mgr));
    // The new device gets init()'s pointer setup, sleep-aware wrapper included.
    CHECK(DisplayManagerTestAccess::pointer_is_sleep_wrapped(mgr));
    // create_input_devices() set a scroll throw of 25; LVGL's own default is 10.
    CHECK(reopened->scroll_throw == 25);

    // And it is watched like the first, so a second drop retries again.
    lv_indev_delete(reopened);
    CHECK(mgr.pointer_input() == nullptr);
    CHECK(DisplayManagerTestAccess::pointer_reopen_pending(mgr));
    if (mgr.keyboard_input()) {
        lv_indev_delete(mgr.keyboard_input());
    }
}

TEST_CASE_METHOD(ApplicationTestFixture,
                 "DisplayManager arms no pointer retry it cannot or must not run",
                 "[application][display][indev][2069]") {
    // lv_deinit() deletes every indev while the manager shuts down.
    const bool shutting_down = GENERATE(false, true);
    CAPTURE(shutting_down);

    DisplayManager mgr;
    std::unique_ptr<MockDrmPointerBackend> backend;
    if (shutting_down) {
        backend = std::make_unique<ReopeningPointerBackend>();
    } else {
        backend = std::make_unique<MockDrmPointerBackend>();
        REQUIRE_FALSE(backend->can_reopen_input_pointer());
    }
    DisplayManagerTestAccess::set_backend(mgr, std::move(backend));
    DisplayManagerTestAccess::create_input_devices(mgr);
    REQUIRE(mgr.pointer_input() != nullptr);

    DisplayManagerTestAccess::set_shutting_down(mgr, shutting_down);
    lv_indev_delete(mgr.pointer_input());

    CHECK(mgr.pointer_input() == nullptr);
    CHECK_FALSE(DisplayManagerTestAccess::pointer_reopen_pending(mgr));
    if (mgr.keyboard_input()) {
        lv_indev_delete(mgr.keyboard_input());
    }
}

namespace {

/// A live pointer that always reports PRESSED at a fixed point.
void live_pointer_a_read_cb(lv_indev_t*, lv_indev_data_t* data) {
    data->point = {100, 100};
    data->state = LV_INDEV_STATE_PRESSED;
}

/// A second, independent live pointer, PRESSED at a point far enough from
/// pointer_a's that the debug-touch tick's <5px movement suppression cannot
/// hide the difference between them.
void live_pointer_b_read_cb(lv_indev_t*, lv_indev_data_t* data) {
    data->point = {300, 300};
    data->state = LV_INDEV_STATE_PRESSED;
}

} // namespace

TEST_CASE_METHOD(ApplicationTestFixture,
                 "DisplayManager's debug-touch timer follows the setting and the current pointer",
                 "[application][display][indev]") {
    DisplayManager mgr;

    lv_indev_t* pointer_a = lv_indev_create();
    lv_indev_set_type(pointer_a, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer_a, live_pointer_a_read_cb);

    lv_indev_t* pointer_b = lv_indev_create();
    lv_indev_set_type(pointer_b, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer_b, live_pointer_b_read_cb);

    DisplayManagerTestAccess::set_pointer(mgr, pointer_a);

    // The timer's plain-function-pointer callback finds its manager through instance().
    struct InstanceGuard {
        DisplayManager* prev = DisplayManager::instance();
        ~InstanceGuard() {
            DisplayManagerTestAccess::set_active_instance(prev);
        }
    } instance_guard;
    DisplayManagerTestAccess::set_active_instance(&mgr);

    struct DebugTouchesGuard {
        bool prev = RuntimeConfig::debug_touches();
        ~DebugTouchesGuard() {
            RuntimeConfig::set_debug_touches(prev);
        }
    } debug_touches_guard;

    RuntimeConfig::set_debug_touches(false);
    lv_timer_t* timer = DisplayManagerTestAccess::install_debug_touch_timer(mgr);
    REQUIRE(timer != nullptr);
    CHECK(timer->period == helix::debug_touch_period_ms(false));
    const uint32_t children_start = lv_obj_get_child_count(lv_layer_top());

    // The tick reads what LVGL cached for the device, so each needs one lv_indev_read().
    RuntimeConfig::set_debug_touches(true);
    lv_indev_read(pointer_a);
    DisplayManagerTestAccess::debug_touch_tick(timer);
    CHECK(timer->period == helix::debug_touch_period_ms(true));
    REQUIRE(lv_obj_get_child_count(lv_layer_top()) == children_start + 1);

    // pointer_a stays alive: a tick reading a copy of it would see the same point, and
    // the <5px movement check would suppress the second ripple.
    lv_indev_read(pointer_b);
    DisplayManagerTestAccess::set_pointer(mgr, pointer_b);
    DisplayManagerTestAccess::debug_touch_tick(timer);
    CHECK(lv_obj_get_child_count(lv_layer_top()) == children_start + 2);

    // A null pointer_input(), as after an unplug, draws nothing.
    DisplayManagerTestAccess::set_pointer(mgr, nullptr);
    DisplayManagerTestAccess::debug_touch_tick(timer);
    CHECK(lv_obj_get_child_count(lv_layer_top()) == children_start + 2);

    DisplayManagerTestAccess::set_pointer(mgr, pointer_b);
    RuntimeConfig::set_debug_touches(false);
    DisplayManagerTestAccess::debug_touch_tick(timer);
    CHECK(timer->period == helix::debug_touch_period_ms(false));

    lv_timer_delete(timer);
    lv_indev_delete(pointer_a);
    lv_indev_delete(pointer_b);
}

namespace {

/// Drives run_rotation_probe() through its 0deg scan and confirm taps, then
/// deletes the pointer asynchronously on the confirming tap - the same moment
/// an unplug mid-probe would - so the probe's closing `if (m_pointer)` guard
/// runs with m_pointer already null.
///
/// The probe reads this callback directly (poll_pointer()/drain_until_release()
/// call lv_indev_get_read_cb() themselves, bypassing LVGL's own indev polling),
/// so each call corresponds to one specific read inside wait_for_tap():
/// 1: scan phase's leftover-contact check (RELEASED, nothing to drain)
/// 2: scan phase's first poll - latches the tap
/// 3: draining the scan tap's release
/// 4: confirm phase's leftover-contact check (RELEASED, nothing to drain)
/// 5: confirm phase's first poll - latches the tap, and schedules the
///    pointer's deletion for the lv_timer_handler() call drain_until_release()
///    is about to make
int g_probe_read_calls = 0;

void async_delete_indev(void* target) {
    lv_indev_delete(static_cast<lv_indev_t*>(target));
}

void scripted_probe_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    ++g_probe_read_calls;
    data->state = (g_probe_read_calls == 2 || g_probe_read_calls == 5) ? LV_INDEV_STATE_PRESSED
                                                                       : LV_INDEV_STATE_RELEASED;
    if (g_probe_read_calls == 5) {
        lv_async_call(async_delete_indev, indev);
    }
}

/// type() == SDL makes run_rotation_probe() skip every set_display_rotation()
/// call and use press-only tap detection, so the pointer above is the whole
/// input surface the probe reads.
class MockRotationProbeBackend : public DisplayBackend {
  public:
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::SDL;
    }
    const char* name() const override {
        return "MockRotationProbeBackend";
    }
    bool is_available() const override {
        return true;
    }
};

} // namespace

TEST_CASE_METHOD(ApplicationTestFixture,
                 "run_rotation_probe's closing guard survives the pointer vanishing on the "
                 "confirming tap",
                 "[application][display][indev][rotation]") {
    g_probe_read_calls = 0;

    DisplayManager mgr;
    DisplayManagerTestAccess::set_backend(mgr, std::make_unique<MockRotationProbeBackend>());
    DisplayManagerTestAccess::set_display(mgr, lv_display_get_default());

    lv_indev_t* pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer, scripted_probe_read_cb);
    DisplayManagerTestAccess::set_pointer(mgr, pointer);
    DisplayManagerTestAccess::watch_pointer(mgr);

    // A sentinel disabled from the start: the only way its counter moves is
    // lv_indev_enable(NULL, true) sweeping every indev, which is exactly what
    // the guarded line exists to avoid once m_pointer is null.
    int sentinel_reads = 0;
    lv_indev_t* sentinel = lv_indev_create();
    lv_indev_set_type(sentinel, LV_INDEV_TYPE_POINTER);
    lv_indev_set_driver_data(sentinel, &sentinel_reads);
    lv_indev_set_read_cb(sentinel, [](lv_indev_t* indev, lv_indev_data_t* data) {
        *static_cast<int*>(lv_indev_get_driver_data(indev)) += 1;
        data->state = LV_INDEV_STATE_RELEASED;
    });
    lv_indev_enable(sentinel, false);

    // run_rotation_probe() calls Config::save() on the confirmed rotation;
    // clearing the path first makes that call a no-op regardless of what
    // another test left in the process-wide Config singleton.
    std::string& cfg_path = helix::ConfigTestAccess::path(*helix::Config::get_instance());
    struct ConfigPathGuard {
        std::string& ref;
        std::string prev = ref;
        ~ConfigPathGuard() {
            ref = prev;
        }
    } config_path_guard{cfg_path};
    cfg_path.clear();

    DisplayManagerTestAccess::run_rotation_probe(mgr);

    REQUIRE(g_probe_read_calls == 5);
    // The confirming tap's async delete ran inside the probe, through the
    // same watch that clears m_pointer on a real unplug.
    REQUIRE(mgr.pointer_input() == nullptr);

    // The guarded lv_indev_enable(m_pointer, true) line was skipped rather
    // than falling back to lv_indev_enable(NULL, true), so nothing besides
    // the deleted device's own watch touched the sentinel.
    lv_indev_read(sentinel);
    CHECK(sentinel_reads == 0);

    lv_indev_delete(sentinel);
}

// Hardware keyboard presence (prestonbrown/helixscreen#1572)

namespace {

/// A backend whose keyboard indev is, or is not, a physical keyboard.
class KeyboardBackend : public DisplayBackend {
  public:
    explicit KeyboardBackend(bool physical) : physical_(physical) {}
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    lv_indev_t* create_input_keyboard() override {
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(indev, [](lv_indev_t*, lv_indev_data_t* data) {
            data->state = LV_INDEV_STATE_RELEASED;
        });
        return indev;
    }
    bool has_hardware_keyboard() const override {
        return physical_;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::FBDEV;
    }
    const char* name() const override {
        return "KeyboardBackend";
    }
    bool is_available() const override {
        return true;
    }

  private:
    bool physical_;
};

struct ScopedKeyboardPresence {
    bool prior = helix::DisplaySettingsManager::instance().hardware_keyboard_present();
    ~ScopedKeyboardPresence() {
        helix::DisplaySettingsManager::instance().set_hardware_keyboard_present(prior);
    }
};

} // namespace

TEST_CASE_METHOD(ApplicationTestFixture,
                 "Input setup reports whether the keyboard it created is a physical one",
                 "[application][display][indev][1572]") {
    ScopedKeyboardPresence restore;
    auto& settings = helix::DisplaySettingsManager::instance();
    for (const bool physical : {true, false}) {
        CAPTURE(physical);
        settings.set_hardware_keyboard_present(!physical);
        DisplayManager mgr;
        DisplayManagerTestAccess::set_backend(mgr, std::make_unique<KeyboardBackend>(physical));
        DisplayManagerTestAccess::create_input_devices(mgr);
        REQUIRE(mgr.keyboard_input() != nullptr);
        CHECK(settings.hardware_keyboard_present() == physical);
        lv_indev_delete(mgr.keyboard_input());
    }
}

// Rotation settle (#1587, #1593)

namespace {

/// A scanout plane that owns every rotation: it takes the angle itself and
/// leaves LVGL unrotated, which un-swaps the resolution LVGL reports.
class PlaneRotationBackend : public MockPointerBackend {
  public:
    void set_display_rotation(lv_display_t* disp, lv_display_rotation_t, int, int) override {
        lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);
    }
};

} // namespace

TEST_CASE_METHOD(ApplicationTestFixture,
                 "width()/height() report the resolution the backend settled on",
                 "[application][display][rotation]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    const lv_display_rotation_t prev = lv_display_get_rotation(disp);
    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);
    const int phys_w = lv_display_get_horizontal_resolution(disp);
    const int phys_h = lv_display_get_vertical_resolution(disp);
    // A square display reads the same either side of a swap and would prove nothing.
    REQUIRE(phys_w != phys_h);

    DisplayManager mgr;
    DisplayManagerTestAccess::set_display(mgr, disp);

    SECTION("a backend rotating through LVGL swaps the reported resolution") {
        DisplayManagerTestAccess::set_backend(mgr, std::make_unique<MockPointerBackend>());
        DisplayManagerTestAccess::settle_display_rotation(mgr, LV_DISPLAY_ROTATION_90, phys_w,
                                                          phys_h);
        CHECK(mgr.width() == phys_h);
        CHECK(mgr.height() == phys_w);
    }

    SECTION("a plane taking the rotation over leaves the reported resolution unswapped") {
        // LVGL is mid-rotation, as on a probe's second candidate, until the plane takes over.
        lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_90);
        DisplayManagerTestAccess::set_backend(mgr, std::make_unique<PlaneRotationBackend>());
        DisplayManagerTestAccess::settle_display_rotation(mgr, LV_DISPLAY_ROTATION_270, phys_w,
                                                          phys_h);
        CHECK(mgr.width() == phys_w);
        CHECK(mgr.height() == phys_h);
    }

    DisplayManagerTestAccess::set_display(mgr, nullptr);
    lv_display_set_rotation(disp, prev);
}

// First-boot orientation

TEST_CASE("a first boot reports the board's panel mount it applied", "[application][display]") {
    helix::test::ScopedBoard board(helix::board::Board::K1);
    helix::ScopedEnv no_force("HELIX_FORCE_ROTATION_PROBE", nullptr);
    helix::ScopedEnv no_env_rotation("HELIX_DISPLAY_ROTATION", nullptr);
    // No saved rotation, as on a first boot; the singleton's display block is put back.
    struct DisplayBlockGuard {
        nlohmann::json& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
        nlohmann::json saved = data.contains("display") ? data["display"] : nlohmann::json();
        DisplayBlockGuard() {
            data["display"] = nlohmann::json::object();
        }
        ~DisplayBlockGuard() {
            if (saved.is_null()) {
                data.erase("display");
            } else {
                data["display"] = saved;
            }
        }
    } display_block;

    struct Row {
        const char* name;
        int width, height;
        int kernel_orientation; // -1: none
        bool first_boot;
        int reported;
    };
    const Row rows[] = {
        {"the K1 panel's mount, which Application saves instead of probing", 480, 800, -1, true,
         270},
        {"another framebuffer: nothing known, the probe runs", 800, 480, -1, true, -1},
        {"a kernel panel_orientation is what the boot applied", 480, 800, 90, true, 90},
        {"not a first boot: nothing to report", 480, 800, -1, false, -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DisplayManager::Config config;
        config.first_boot_probe = row.first_boot;
        config.kernel_orientation = row.kernel_orientation;
        if (row.kernel_orientation >= 0) {
            config.rotation = row.kernel_orientation;
        }
        display_block.data["display"] = nlohmann::json::object();
        DisplayManager mgr;
        DisplayManagerTestAccess::set_size(mgr, row.width, row.height);
        DisplayManagerTestAccess::apply_startup_rotation(mgr, config);
        CHECK(mgr.first_boot_orientation() == row.reported);
    }
}
