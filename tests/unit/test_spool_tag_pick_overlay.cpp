// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_spool.h"
#include "ui_nav.h"
#include "ui_spool_tag_pick_overlay.h"
#include "ui_spool_tag_prompt.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/toast_log.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "mock/lanetag_mock_producer.h"
#include "spool_tag_controller.h"
#include "spool_tag_service.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackendMock;
using helix::AmsState;
using helix::ui::get_spool_tag_pick_overlay;
using helix::ui::SpoolTagPickOverlay;
namespace st = helix::spool_tags;

namespace {

/// LVGLUITestFixture: the panel's XML needs every component registered.
struct PickFixture : public LVGLUITestFixture {
    helix::test::OverlayNavScope nav{test_screen()};

    ~PickFixture() override {
        get_spool_tag_pick_overlay().withdraw();
        AmsState::instance().set_backend(nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A four-lane mock unit on AmsState, its subjects synced.
    static void install_backend() {
        auto mock = std::make_unique<AmsBackendMock>(4);
        REQUIRE(mock->start().success());
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
    }

    static helix::spool_tags::Scan scan() {
        helix::spool_tags::Scan s;
        s.uid = "402EC402";
        s.title = "Snapmaker PLA SnapSpeed";
        s.material = "PLA";
        s.color_rgb = 0x080A0D;
        return s;
    }

    SpoolTagPickOverlay::Handlers handlers() {
        SpoolTagPickOverlay::Handlers h;
        h.on_pick = [this](int answer) { picked = answer; };
        h.on_create = [this] { ++created; };
        h.on_dismiss = [this] { ++dismissed; };
        return h;
    }

    bool open(std::vector<int> slots, st::Choices offer = {}) {
        const bool shown = get_spool_tag_pick_overlay().open(scan(), std::move(slots),
                                                             std::move(offer), handlers());
        process_lvgl(400);
        return shown;
    }

    static bool picker_open() {
        lv_obj_t* root = get_spool_tag_pick_overlay().get_root();
        return root != nullptr && helix::nav::is_open(root);
    }

    static lv_obj_t* find(const char* name) {
        return lv_obj_find_by_name(get_spool_tag_pick_overlay().get_root(), name);
    }

    static lv_obj_t* lane_list() {
        lv_obj_t* list = find("spool_tag_lane_choices");
        REQUIRE(list != nullptr);
        return list;
    }

    void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
        process_lvgl(400);
    }

    std::optional<int> picked;
    int created = 0;
    int dismissed = 0;
};

} // namespace

TEST_CASE_METHOD(PickFixture, "Spool tag pick: a lane tap answers that lane and cancels nothing",
                 "[spool_tags][spool_tag_pick]") {
    install_backend();
    // Out of order, so a choice's position is never its lane.
    REQUIRE(open({3, 1}));
    lv_obj_t* list = lane_list();
    REQUIRE(lv_obj_get_child_count(list) == 2);

    // Each choice names its lane's material as the backend holds it.
    const std::string lane3 = AmsState::instance().get_backend()->get_slot_info(3).material;
    REQUIRE_FALSE(lane3.empty());
    lv_obj_t* material = lv_obj_find_by_name(lv_obj_get_child(list, 0), "spool_material_3");
    REQUIRE(material != nullptr);
    CHECK(std::string(lv_label_get_text(material)) == lane3);

    tap(lv_obj_get_child(list, 0));
    REQUIRE(picked.has_value());
    CHECK(*picked == 3);
    CHECK(dismissed == 0);
    CHECK_FALSE(picker_open());
}

TEST_CASE_METHOD(PickFixture, "Spool tag pick: Back cancels; a withdrawal does not",
                 "[spool_tags][spool_tag_pick]") {
    install_backend();
    REQUIRE(open({0, 1}));

    SECTION("Back") {
        helix::nav::go_back();
        process_lvgl(400);
        CHECK(dismissed == 1);
    }
    SECTION("a withdrawal") {
        get_spool_tag_pick_overlay().withdraw();
        process_lvgl(400);
        CHECK(dismissed == 0);
    }
    CHECK_FALSE(picked.has_value());
    CHECK_FALSE(picker_open());
}

TEST_CASE_METHOD(PickFixture,
                 "Spool tag pick: with no filament system, the reader's own slots are offered",
                 "[spool_tags][spool_tag_pick]") {
    helix::spool_tags::Choices offer;
    offer.slots.push_back({1, "", "Left", "PLA", 0xFF0000, true});
    offer.slots.push_back({2, "", "Right", "", std::nullopt, false});
    // Add to Spoolman shows only when the reader can create.
    offer.create_spool = GENERATE(false, true);
    REQUIRE(open({}, offer));
    lv_obj_t* add = find("btn_primary");
    REQUIRE(add != nullptr);
    CHECK(lv_obj_is_hidden(add) == !offer.create_spool);
    if (offer.create_spool) {
        tap(add);
        CHECK(created == 1);
        CHECK(dismissed == 0);
        return;
    }
    lv_obj_t* list = lane_list();
    REQUIRE(lv_obj_get_child_count(list) == 2);
    lv_obj_t* label = lv_obj_find_by_name(lv_obj_get_child(list, 1), "source_label");
    REQUIRE(label != nullptr);
    CHECK(std::string(lv_label_get_text(label)) == "Right");

    tap(lv_obj_get_child(list, 1));
    REQUIRE(picked.has_value());
    CHECK(*picked == 1); // the choice's index; the prompt maps it to the source's slot
}

TEST_CASE("Spool tag pick: the details line lists what the tag states, in order",
          "[spool_tags][spool_tag_pick]") {
    helix::spool_tags::Scan s;
    s.material = "PETG";
    // A tag with no filament block names only its material.
    CHECK(SpoolTagPickOverlay::details_text(s) == "PETG");

    helix::spool_tags::ScanFilament f;
    f.weight_g = 500.0f;
    f.nozzle_min_c = 190;
    f.nozzle_max_c = 230;
    f.bed_c = 60;
    s.filament = f;
    CHECK(SpoolTagPickOverlay::details_text(s) == "500 g \xC2\xB7 190-230\xC2\xB0"
                                                  "C \xC2\xB7 bed 60\xC2\xB0"
                                                  "C");

    // A part the tag leaves out leaves no separator behind.
    s.filament->nozzle_min_c.reset();
    s.filament->weight_g.reset();
    CHECK(SpoolTagPickOverlay::details_text(s) == "230\xC2\xB0"
                                                  "C \xC2\xB7 bed 60\xC2\xB0"
                                                  "C");
}

namespace {

/// The prompt as the app runs it, its tag source a producer under the test's hand.
struct PromptFixture : public PickFixture {
    helix::mock::LanetagMockProducer producer;
    std::vector<std::string> calls;

    PromptFixture() {
        install_backend();
        helix::ui::start_spool_tag_prompt(st::version_subject(), st::subjects_lifetime());
        st::controller().attach(
            [this](const std::string& method, const nlohmann::json& params,
                   std::function<void(const nlohmann::json&)> ok,
                   std::function<void(const std::string&)> fail) {
                calls.push_back(method.substr(method.rfind('.') + 1));
                const auto reply = producer.call(calls.back(), params);
                reply.ok ? ok(reply.result) : fail(reply.error);
            },
            [](int, const st::Scan&, auto done) { done(std::nullopt); });
        push();
    }
    ~PromptFixture() override {
        st::controller().detach();
        helix::ui::UpdateQueue::instance().drain();
    }
    void push() {
        st::controller().update_from_status({{"lanetag_klipper", producer.status()}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(400);
    }
    void read_tag() {
        producer.scan({{"uid", "04A1B2C3D4E5F6"}, {"title", "Generic PETG"}, {"material", "PETG"}});
        push();
    }
};

} // namespace

TEST_CASE_METHOD(PromptFixture,
                 "Spool tag prompt: the toast gives way to the picker, or to nothing",
                 "[spool_tags][spool_tag_pick]") {
    helix::test::ToastLog toasts;
    read_tag();
    REQUIRE(toasts.shown.size() == 1);
    REQUIRE_FALSE(helix::ui::last_action_toast_dismissed());
    REQUIRE_FALSE(picker_open());

    SECTION("another screen answered the picker") {
        st::controller().set_may_lease(true);
        push();
        REQUIRE(picker_open());
        REQUIRE(producer.call("cancel", nlohmann::json::object()).ok);
        push();
        CHECK_FALSE(picker_open());
        CHECK(std::count(calls.begin(), calls.end(), "cancel") == 0);
    }
    SECTION("this screen became the one that asks") {
        st::controller().set_may_lease(true);
        push();
        CHECK(picker_open());
    }
    SECTION("the read is gone") {
        REQUIRE(producer.call("cancel", nlohmann::json::object()).ok);
        push();
        CHECK_FALSE(picker_open());
    }
    CHECK(toasts.shown.size() == 1);
    CHECK(helix::ui::last_action_toast_dismissed());
}
