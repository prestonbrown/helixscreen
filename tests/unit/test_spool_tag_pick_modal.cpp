// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_spool.h"
#include "ui_modal.h"
#include "ui_spool_tag_pick_modal.h"
#include "ui_spool_tag_prompt.h"

#include "../lvgl_ui_test_fixture.h"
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
using helix::ui::LaneState;
using helix::ui::LaneSummary;
using helix::ui::SpoolTagPickModal;
namespace st = helix::spool_tags;

namespace {

/// LVGLUITestFixture: the modal's XML needs every component registered.
struct PickFixture : public LVGLUITestFixture {
    ~PickFixture() override {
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

    SpoolTagPickModal::Handlers handlers() {
        SpoolTagPickModal::Handlers h;
        h.on_pick = [this](int answer) { picked = answer; };
        h.on_create = [this] { ++created; };
        h.on_dismiss = [this] { ++dismissed; };
        h.on_closed = [this] { ++closed; };
        return h;
    }

    static lv_obj_t* lane_list(SpoolTagPickModal& modal) {
        lv_obj_t* list = lv_obj_find_by_name(modal.dialog(), "spool_tag_lane_choices");
        REQUIRE(list != nullptr);
        return list;
    }

    static void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::optional<int> picked;
    int created = 0;
    int dismissed = 0;
    int closed = 0;
};

} // namespace

TEST_CASE_METHOD(PickFixture, "Spool tag pick: a lane tap answers that lane and cancels nothing",
                 "[spool_tags][spool_tag_pick]") {
    install_backend();
    // Out of order, so a choice's position is never its lane.
    SpoolTagPickModal modal(scan(), {3, 1}, {}, handlers());
    REQUIRE(modal.show(test_screen()));
    lv_obj_t* list = lane_list(modal);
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
    CHECK_FALSE(modal.is_visible());
    CHECK(closed == 1);
}

TEST_CASE_METHOD(PickFixture,
                 "Spool tag pick: Cancel and a backdrop tap cancel; a withdrawal does not",
                 "[spool_tags][spool_tag_pick]") {
    install_backend();
    SpoolTagPickModal modal(scan(), {0, 1}, {}, handlers());
    REQUIRE(modal.show(test_screen()));

    SECTION("Cancel") {
        tap(lv_obj_find_by_name(modal.dialog(), "btn_secondary"));
        CHECK(dismissed == 1);
    }
    SECTION("the backdrop") {
        modal.hide(ModalCloseReason::BackdropTap);
        CHECK(dismissed == 1);
    }
    SECTION("a withdrawal") {
        modal.withdraw();
        CHECK(dismissed == 0);
    }
    CHECK_FALSE(picked.has_value());
    CHECK_FALSE(modal.is_visible());
    CHECK(closed == 1);
}

TEST_CASE_METHOD(PickFixture,
                 "Spool tag pick: Add to Spoolman shows only when the reader can create",
                 "[spool_tags][spool_tag_pick]") {
    install_backend();
    helix::spool_tags::Choices offer;
    offer.create_spool = GENERATE(false, true);
    SpoolTagPickModal modal(scan(), {0}, offer, handlers());
    REQUIRE(modal.show(test_screen()));
    lv_obj_t* add = lv_obj_find_by_name(modal.dialog(), "btn_primary");
    REQUIRE(add != nullptr);
    CHECK(lv_obj_is_hidden(add) == !offer.create_spool);
    if (offer.create_spool) {
        tap(add);
        CHECK(created == 1);
        CHECK(dismissed == 0);
    }
}

TEST_CASE_METHOD(PickFixture,
                 "Spool tag pick: with no filament system, the reader's own slots are offered",
                 "[spool_tags][spool_tag_pick]") {
    helix::spool_tags::Choices offer;
    offer.slots.push_back({1, "", "Left", "PLA", 0xFF0000, true});
    offer.slots.push_back({2, "", "Right", "", std::nullopt, false});
    SpoolTagPickModal modal(scan(), {}, offer, handlers());
    REQUIRE(modal.show(test_screen()));
    lv_obj_t* list = lane_list(modal);
    REQUIRE(lv_obj_get_child_count(list) == 2);
    lv_obj_t* label = lv_obj_find_by_name(lv_obj_get_child(list, 1), "source_label");
    REQUIRE(label != nullptr);
    CHECK(std::string(lv_label_get_text(label)) == "Right");

    tap(lv_obj_get_child(list, 1));
    REQUIRE(picked.has_value());
    CHECK(*picked == 1); // the choice's index; the prompt maps it to the source's slot
}

TEST_CASE("Lane remaining text: grams when known and they fit, else the percent",
          "[spool_tags][ams_mini]") {
    LaneSummary lane;
    lane.state = LaneState::Present;
    lane.remaining_pct = 85;
    lane.remaining_g = 850.0f;
    CHECK(helix::ui::lane_remaining_text(lane, true) == "850 g");
    CHECK(helix::ui::lane_remaining_text(lane, false) == "85%");

    lane.remaining_g = -1.0f;
    CHECK(helix::ui::lane_remaining_text(lane, true) == "85%");

    lane.remaining_pct = -1;
    CHECK(helix::ui::lane_remaining_text(lane, true).empty());

    // An empty lane says so in its material label.
    lane.state = LaneState::Empty;
    lane.remaining_pct = 85;
    lane.remaining_g = 850.0f;
    CHECK(helix::ui::lane_remaining_text(lane, true).empty());
}

TEST_CASE("Spool tag pick: the details line lists what the tag states, in order",
          "[spool_tags][spool_tag_pick]") {
    helix::spool_tags::Scan s;
    s.material = "PETG";
    // A tag with no filament block names only its material.
    CHECK(SpoolTagPickModal::details_text(s) == "PETG");

    helix::spool_tags::ScanFilament f;
    f.weight_g = 500.0f;
    f.nozzle_min_c = 190;
    f.nozzle_max_c = 230;
    f.bed_c = 60;
    s.filament = f;
    CHECK(SpoolTagPickModal::details_text(s) == "500 g \xC2\xB7 190-230\xC2\xB0"
                                                "C \xC2\xB7 bed 60\xC2\xB0"
                                                "C");

    // A part the tag leaves out leaves no separator behind.
    s.filament->nozzle_min_c.reset();
    s.filament->weight_g.reset();
    CHECK(SpoolTagPickModal::details_text(s) == "230\xC2\xB0"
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

TEST_CASE_METHOD(PromptFixture, "Spool tag prompt: the picker closes when the read is gone",
                 "[spool_tags][spool_tag_pick]") {
    st::controller().set_may_lease(true);
    push();
    read_tag();
    REQUIRE_FALSE(ModalStack::instance().stack_empty());

    // Someone answered it on another screen.
    REQUIRE(producer.call("cancel", nlohmann::json::object()).ok);
    push();
    CHECK(ModalStack::instance().stack_empty());
    CHECK(std::count(calls.begin(), calls.end(), "cancel") == 0);
}

TEST_CASE_METHOD(PromptFixture,
                 "Spool tag prompt: the toast gives way to the picker, or to nothing",
                 "[spool_tags][spool_tag_pick]") {
    helix::test::ToastLog toasts;
    read_tag();
    REQUIRE(toasts.shown.size() == 1);
    REQUIRE_FALSE(helix::ui::last_action_toast_dismissed());
    REQUIRE(ModalStack::instance().stack_empty());

    SECTION("this screen became the one that asks") {
        st::controller().set_may_lease(true);
        push();
        CHECK_FALSE(ModalStack::instance().stack_empty());
    }
    SECTION("the read is gone") {
        REQUIRE(producer.call("cancel", nlohmann::json::object()).ok);
        push();
        CHECK(ModalStack::instance().stack_empty());
    }
    CHECK(toasts.shown.size() == 1);
    CHECK(helix::ui::last_action_toast_dismissed());
}
