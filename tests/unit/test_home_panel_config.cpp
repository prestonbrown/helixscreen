// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_home.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/home_panel_test_access.h"
#include "../test_helpers/scoped_widget_factory.h"
#include "active_theme.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "home_edit_mode_test_helpers.h"
#include "home_layout_share.h"
#include "input_settings_manager.h"
#include "lock_manager.h"
#include "lvgl_test_fixture.h"
#include "panel_widget.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_image_manager.h"
#include "system/usage_actions.h"
#include "theme_manager.h"

#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// A Home config change that only moves widgets re-seats the built tiles; one
//        that changes which widgets are shown builds the page again.

using helix::PanelWidget;
using helix::PanelWidgetManager;
using helix_test::ScopedWidgetFactory;

namespace {

constexpr int kTpc = helix::GridLayout::TRACKS_PER_CELL;

struct StubWidget : PanelWidget {
    explicit StubWidget(std::string id) : PanelWidget(id) {}
    void attach(lv_obj_t*, lv_obj_t*) override {}
    void detach() override {}
    std::string get_component_name() const override {
        return "test_home_reseat_stub";
    }
    void save_widget_config_for_test(const nlohmann::json& config) {
        save_widget_config(config);
    }
};

helix::WidgetFactory stub_factory() {
    return [](const std::string& wid) { return std::unique_ptr<PanelWidget>(new StubWidget(wid)); };
}

nlohmann::json entry(const char* id, bool enabled, int col, int row) {
    return {{"id", id},   {"enabled", enabled}, {"col", col},
            {"row", row}, {"colspan", kTpc},    {"rowspan", kTpc}};
}

/// The widgets on a second page: the main page also takes every registry widget its
/// saved list lacks, auto-placed, which no in-place path can keep.
nlohmann::json layout(nlohmann::json widgets) {
    return {{"main_page_index", 0},
            {"next_page_id", 2},
            {"pages",
             {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
              {{"id", "second"}, {"widgets", std::move(widgets)}}}}};
}

/// Holds the active printer's Home layout for the test and puts it back after.
struct ScopedHomeLayout {
    helix::Config* cfg = helix::Config::get_instance();
    std::string key = cfg->df() + "panel_widgets/home";
    nlohmann::json saved = cfg->get<nlohmann::json>(key, nlohmann::json());
    ~ScopedHomeLayout() {
        cfg->set<nlohmann::json>(key, saved);
        PanelWidgetManager::instance().clear_panel_config("home");
        PanelWidgetManager::instance().get_widget_config("home").mark_dirty();
    }
    void set(const nlohmann::json& home) {
        cfg->set<nlohmann::json>(key, home);
        PanelWidgetManager::instance().clear_panel_config("home");
        PanelWidgetManager::instance().get_widget_config("home").mark_dirty();
    }
};

// The main page auto-places every registered widget, so their subjects must exist, and
// before the stubs take over two of the factories.
struct WidgetSubjects : XMLTestFixture {
    WidgetSubjects() {
        helix::test::init_panel_widget_subjects();
        lv_xml_register_component_from_data(
            "test_home_reseat_stub",
            "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    }
};

struct ReseatFixture : WidgetSubjects {
    ScopedWidgetFactory shutdown_stub{"shutdown", stub_factory()};
    ScopedWidgetFactory lock_stub{"lock", stub_factory()};
    ScopedHomeLayout home;
    HomePanel& panel = get_global_home_panel();
    lv_obj_t* container = nullptr; ///< the second page

    void build_two_pages() {
        lv_obj_t* main_container = lv_obj_create(test_screen());
        container = lv_obj_create(test_screen());
        for (lv_obj_t* c : {main_container, container}) {
            lv_obj_set_size(c, 800, 480);
            lv_obj_update_layout(c);
        }
        HomePanelTestAccess::set_page_containers(panel, {main_container, container});
    }

    /// Apply `widgets` to the second page as an edit of the saved layout does.
    void change(const nlohmann::json& widgets) {
        home.set(layout(widgets));
        PanelWidgetManager::instance().notify_config_changed("home");
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(container);
    }

    lv_obj_t* tile(const char* id) {
        return lv_obj_find_by_name(container, id);
    }
};

} // namespace

TEST_CASE_METHOD(ReseatFixture,
                 "Home config change: moved widgets keep their tiles, a new widget set rebuilds",
                 "[home][reseat]") {
    REQUIRE(helix::GridLayout::gutter_px() > 0);
    home.set(layout({entry("shutdown", true, 0, 0), entry("lock", true, 2 * kTpc, 0)}));
    build_two_pages();
    HomePanelTestAccess::register_config_rebuild_callback(panel);
    HomePanelTestAccess::populate(panel);
    lv_obj_update_layout(container);
    lv_obj_t* shutdown = tile("shutdown");
    lv_obj_t* lock = tile("lock");
    REQUIRE(shutdown != nullptr);
    REQUIRE(lock != nullptr);

    // Same widgets, swapped: the tiles move, nothing is rebuilt.
    change({entry("shutdown", true, 2 * kTpc, 0), entry("lock", true, 0, 0)});
    CHECK(tile("shutdown") == shutdown);
    CHECK(tile("lock") == lock);
    CHECK(lv_obj_get_style_grid_cell_column_pos(shutdown, LV_PART_MAIN) == 2 * kTpc);
    CHECK(lv_obj_get_style_grid_cell_column_pos(lock, LV_PART_MAIN) == 0);

    // A widget that saved its config applied it in place: the next change rebuilds, even
    // back to the config the page was built from.
    {
        StubWidget saver("lock");
        saver.set_panel_id("home");
        saver.save_widget_config_for_test({{"style", "compact"}});
    }
    change({entry("shutdown", true, 0, 0), entry("lock", true, 2 * kTpc, 0)});
    lv_obj_t* after_save = tile("lock");
    REQUIRE(after_save != nullptr);
    CHECK(after_save != lock);
    shutdown = tile("shutdown");
    REQUIRE(shutdown != nullptr);

    // One widget dropped: the page is built again.
    change({entry("shutdown", true, 2 * kTpc, 0), entry("lock", false, 0, 0)});
    CHECK(tile("lock") == nullptr);
    lv_obj_t* rebuilt = tile("shutdown");
    REQUIRE(rebuilt != nullptr);
    CHECK(rebuilt != shutdown);

    // Same widget, new per-widget config: built again with it.
    nlohmann::json configured = entry("shutdown", true, 2 * kTpc, 0);
    configured["config"] = {{"style", "compact"}};
    change({configured, entry("lock", false, 0, 0)});
    lv_obj_t* reconfigured = tile("shutdown");
    REQUIRE(reconfigured != nullptr);
    CHECK(reconfigured != rebuilt);

    PanelWidgetManager::instance().unregister_rebuild_callback("home");
    HomePanelTestAccess::clear_page_containers(panel);
}

TEST_CASE_METHOD(ReseatFixture,
                 "Home config change: a new page count rebuilds the carousel to match",
                 "[home][reseat][web_setup]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/components/home_page_container.xml") ==
            LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/components/home_next_page_slot.xml") ==
            LV_RESULT_OK);
    home.set(layout({entry("shutdown", true, 0, 0)}));

    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_set_size(root, 800, 480);
    lv_obj_t* host = lv_obj_create(root);
    lv_obj_set_name(host, "carousel_host");
    lv_obj_set_size(host, LV_PCT(100), LV_PCT(100));
    HomePanelTestAccess::set_panel_root(panel, root);
    HomePanelTestAccess::build_carousel(panel);
    HomePanelTestAccess::register_config_rebuild_callback(panel);
    REQUIRE(HomePanelTestAccess::page_containers(panel).size() == 2);

    // A third page, as a layout applied from Web Setup adds one.
    nlohmann::json three = layout({entry("shutdown", true, 0, 0)});
    three["pages"].push_back({{"id", "third"}, {"widgets", {entry("lock", true, 0, 0)}}});
    three["next_page_id"] = 3;
    home.set(three);
    // From inside a queued callback, as the screen server's apply runs it: the
    // carousel teardown's drain is then nested in the batch.
    helix::ui::queue_update("test::web_apply",
                            [] { PanelWidgetManager::instance().notify_config_changed("home"); });
    helix::ui::UpdateQueue::instance().drain();
    auto containers = HomePanelTestAccess::page_containers(panel);
    REQUIRE(containers.size() == 3);
    lv_obj_update_layout(root);
    CHECK(lv_obj_find_by_name(containers[2], "lock") != nullptr);

    // Back to two pages: the third container goes with its page.
    home.set(layout({entry("shutdown", true, 0, 0)}));
    helix::ui::queue_update("test::web_apply",
                            [] { PanelWidgetManager::instance().notify_config_changed("home"); });
    helix::ui::UpdateQueue::instance().drain();
    CHECK(HomePanelTestAccess::page_containers(panel).size() == 2);

    PanelWidgetManager::instance().unregister_rebuild_callback("home");
    HomePanelTestAccess::release_carousel(panel);
    HomePanelTestAccess::set_panel_root(panel, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ReseatFixture,
                 "Home theme change: new spacing and separate cards re-lay the pages live",
                 "[home][reseat][theme]") {
    // Touching widgets: fused, they share one card.
    home.set(layout({entry("shutdown", true, 0, 0), entry("lock", true, kTpc, 0)}));

    build_two_pages();
    HomePanelTestAccess::populate(panel);
    HomePanelTestAccess::observe_theme_look(panel);

    // Card backgrounds are the container's unnamed children.
    auto cards = [this]() {
        int n = 0;
        for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
            if (!lv_obj_get_name(lv_obj_get_child(container, static_cast<int32_t>(i)))) {
                ++n;
            }
        }
        return n;
    };
    REQUIRE(lv_obj_get_style_pad_column(container, LV_PART_MAIN) == 5);
    REQUIRE(cards() == 1);

    helix::ThemeData theme = helix::active_theme();
    theme.properties.widget_spacing = 1;
    theme.properties.card_style = helix::CardStyle::Separate;
    theme_manager_preview(theme);
    REQUIRE(advance_until(
        [&]() { return lv_obj_get_style_pad_column(container, LV_PART_MAIN) == 10; }, 200));
    lv_obj_update_layout(container);
    CHECK(lv_obj_get_style_pad_row(container, LV_PART_MAIN) == 10);
    CHECK(cards() == 2);

    HomePanelTestAccess::stop_observing_theme(panel);
    HomePanelTestAccess::clear_page_containers(panel);
}

// #1245: the Touch & Input toggle and the lock screen both stop the long press that
//        opens home-grid edit mode.
//
// Both checks live in should_suppress_edit_mode() (src/ui/home/ui_panel_home.cpp), reached
// through the LV_EVENT_LONG_PRESSED handler the XML wires onto the carousel host.

using helix_test::make_long_press_container;
using helix_test::ScopedHomePanelPage;
using helix_test::ScopedInputSettings;
using helix_test::ScopedLockState;

TEST_CASE_METHOD(LVGLTestFixture,
                 "leaving edit mode counts a layout edit only when the layout changed",
                 "[home][grid_edit][edit_mode][feature_actions]") {
    using helix::usage::Action;
    ScopedLockState lock_state;
    ScopedInputSettings input_settings(true);
    HomePanel& panel = get_global_home_panel();
    lv_obj_t* container = make_long_press_container(test_screen());
    ScopedHomePanelPage page(panel, container);
    auto& config = helix::PanelWidgetManager::instance().get_widget_config("home");
    const uint32_t before = helix::usage::pending(Action::HomeLayoutEdited);

    lv_obj_send_event(container, LV_EVENT_LONG_PRESSED, nullptr);
    REQUIRE(HomePanelTestAccess::edit_mode_active(panel));
    panel.exit_grid_edit_mode();
    CHECK(helix::usage::pending(Action::HomeLayoutEdited) == before);

    lv_obj_send_event(container, LV_EVENT_LONG_PRESSED, nullptr);
    REQUIRE(HomePanelTestAccess::edit_mode_active(panel));
    const int added = config.add_page(config.generate_page_id());
    REQUIRE(added >= 0);
    panel.exit_grid_edit_mode();
    CHECK(helix::usage::pending(Action::HomeLayoutEdited) == before + 1);
    config.remove_page(static_cast<size_t>(added));
}

// HomePanel's image_changed observer must carry
//        PrinterImageManager's SubjectLifetime, or its guard dereferences an
//        observer node that deinit_subjects() freed.
//
// PrinterImageManager::deinit_subjects() runs lv_subject_deinit() on
// image_changed_subject_, which frees every observer node on it. It does not
// bump the ObserverGuard invalidation epoch (only
// StaticSubjectRegistry::deinit_all() is paired with that), so the epoch
// defence never trips for it. The only protection for an outside observer is
// the death token handed out by PrinterImageManager::get_subjects_lifetime().
// HomePanel attaches its observer in the constructor and resets the guard only
// at member destruction — after deinit_subjects() has already run — so without
// the token that reset calls lv_observer_delete() on a freed node.

using helix::ui::UpdateQueue;

namespace {

class HomeImageChangedLifetimeFixture : public LVGLUITestFixture {
  public:
    HomeImageChangedLifetimeFixture() {
        // init() is idempotent and only initializes the subject once; it must
        // have run before the baseline is taken.
        helix::PrinterImageManager::instance().init();

        subject_ = helix::PrinterImageManager::instance().get_image_changed_subject();
        REQUIRE(subject_ != nullptr);
        baseline_observers_ = lv_ll_get_len(&subject_->subs_ll);

        // The observer attaches in HomePanel's constructor; create() is not
        // needed to exercise the teardown path under test.
        panel_ = std::make_unique<HomePanel>(state(), nullptr);
    }

    ~HomeImageChangedLifetimeFixture() override {
        UpdateQueue::instance().drain();
        panel_.reset();
        UpdateQueue::instance().drain();
        // deinit_subjects() in a test body frees the observers of every
        // process-lifetime panel; re-initialize so the next test sees a live
        // manager.
        helix::PrinterImageManager::instance().init();
    }

    /// Destroy the panel the way StaticPanelRegistry::destroy_all() does.
    void panel_release() {
        UpdateQueue::instance().drain();
        panel_.reset();
    }

  protected:
    lv_subject_t* subject_ = nullptr;
    size_t baseline_observers_ = 0;

  private:
    std::unique_ptr<HomePanel> panel_;
};

} // namespace

TEST_CASE_METHOD(
    HomeImageChangedLifetimeFixture,
    "HomePanel image_changed observer survives manager deinit without touching freed nodes",
    "[observer][raii][crash_hardening][home_panel]") {
    // The panel must have actually attached an observer to the subject this
    // test is about to deinit, or the rest passes vacuously.
    REQUIRE(lv_ll_get_len(&subject_->subs_ll) > baseline_observers_);

    // The death signal observers rely on: flipped by deinit_subjects() while
    // every shared_ptr copy is still held.
    auto lifetime = helix::PrinterImageManager::instance().get_subjects_lifetime();
    REQUIRE(lifetime != nullptr);
    REQUIRE(*lifetime);

    // The teardown path under test: frees every observer node on the subject
    // WITHOUT bumping the ObserverGuard invalidation epoch.
    helix::PrinterImageManager::instance().deinit_subjects();
    CHECK_FALSE(*lifetime);
    CHECK(lv_ll_get_len(&subject_->subs_ll) == 0);

    // Destroying the panel resets its guard. With the death token the reset
    // skips lv_observer_delete(); without it this is a double free of a node
    // lv_subject_deinit() already freed.
    panel_release();

    // The subject storage lives in the manager singleton, so the pointer is
    // still valid here: re-init and notify through it. No observer may be
    // left attached from the destroyed panel.
    helix::PrinterImageManager::instance().init();
    lv_subject_set_int(subject_, lv_subject_get_int(subject_) + 1);
    UpdateQueue::instance().drain();
    CHECK(lv_ll_get_len(&subject_->subs_ll) == 0);
}

TEST_CASE_METHOD(HomeImageChangedLifetimeFixture,
                 "HomePanel image_changed observer is removed when the panel dies after an "
                 "invalidation epoch bump",
                 "[observer][raii][crash_hardening][home_panel]") {
    REQUIRE(lv_ll_get_len(&subject_->subs_ll) > baseline_observers_);

    // A teardown elsewhere bumps the process-global epoch; this subject is not freed by it.
    ObserverGuard::invalidate_all();
    panel_release();

    // Skipped removal would leave the dead panel's observer on the live subject.
    CHECK(lv_ll_get_len(&subject_->subs_ll) == baseline_observers_);
    lv_subject_set_int(subject_, lv_subject_get_int(subject_) + 1);
    UpdateQueue::instance().drain();
}

using namespace helix::home_layout;
using json = nlohmann::json;

namespace {

json entry(const std::string& id, json config = nullptr) {
    json e = {{"id", id}, {"enabled", true}, {"col", 0},
              {"row", 0}, {"colspan", 1},    {"rowspan", 1}};
    if (!config.is_null()) {
        e["config"] = std::move(config);
    }
    return e;
}

json page(int id, std::initializer_list<json> widgets) {
    return {{"id", id}, {"widgets", json(widgets)}};
}

json serialized(std::initializer_list<json> pages, int main_index = 0) {
    return {{"pages", json(pages)},
            {"main_page_index", main_index},
            {"next_page_id", 9},
            {"default", {{"signature", "x"}, {"hash", "h"}}}};
}

} // namespace

TEST_CASE("strip_screen_scoped: an earlier dropped page shifts main_page_index down",
          "[home_layout_share]") {
    json pages = serialized(
        {page(1, {entry("clock")}), page(2, {entry("led")}), page(3, {entry("host_health")})}, 2);
    REQUIRE(strip_screen_scoped(pages));
    REQUIRE(pages["pages"].size() == 2);
    REQUIRE(pages["main_page_index"] == 1);
    REQUIRE(pages["pages"][1]["id"] == 3);
}
