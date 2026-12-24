// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the spool panel's surfaces show for a source: the menu and edit modal leave out what
// the source cannot do, a weight the source does not state reads as unknown, and the panel
// lists a printer's registry spools without Spoolman.

#include "ui_panel_spoolman.h"
#include "ui_spool_canvas.h"
#include "ui_spoolman_edit_overlay.h"
#include "ui_spoolman_list_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/golden_json.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "label_printer_settings.h"
#include "mock/lanetag_mock_producer.h"
#include "panel_lifecycle.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
namespace st = helix::spool_tags;
using helix::ISpoolSource;
using helix::SpoolSourceCaps;

namespace {

SpoolInfo spool_of(int id, double remaining) {
    SpoolInfo s;
    s.id = id;
    s.vendor = "Example";
    s.material = "PLA";
    s.filament_name = "PLA Basic";
    s.color_hex = "1E88E5";
    s.initial_weight_g = remaining < 0 ? 0 : 1000;
    s.remaining_weight_g = remaining;
    return s;
}

/// A source that records what it is asked to save.
class FakeSource final : public ISpoolSource {
  public:
    explicit FakeSource(SpoolSourceCaps caps) : caps_(caps) {}
    const SpoolSourceCaps& caps() const override {
        return caps_;
    }
    void list(ListDone ok, Fail) override {
        ok({});
    }
    void edit(const SpoolInfo& was, const SpoolInfo& edited, Done ok, Fail fail) override {
        edits.emplace_back(was, edited);
        if (answer == Answer::Hold) {
            held_ok.push_back(std::move(ok));
            held_fail.push_back(std::move(fail));
        } else if (answer == Answer::Fail) {
            fail("server said no");
        } else {
            ok();
        }
    }
    void archive(int, Done ok, Fail) override {
        ok();
    }
    void remove(int, Done ok, Fail) override {
        ok();
    }
    std::vector<std::pair<SpoolInfo, SpoolInfo>> edits;
    /// What edit() does: answer at once, fail, or keep the answer for the test to send.
    enum class Answer { Ok, Fail, Hold };
    Answer answer = Answer::Ok;
    std::vector<Done> held_ok;
    std::vector<Fail> held_fail;

  private:
    SpoolSourceCaps caps_;
};

void settle(LVGLUITestFixture& f) {
    for (int i = 0; i < 3; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        f.process_lvgl(20);
    }
}

lv_obj_t* widget(const char* name) {
    return lv_obj_find_by_name(lv_screen_active(), name);
}

std::string text_of(lv_obj_t* label) {
    return label != nullptr ? lv_label_get_text(label) : "<no widget>";
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool edit: the price field and Print Label follow what the source can do",
                 "[spool_source][edit_modal]") {
    const bool full = GENERATE(false, true);
    CAPTURE(full);
    // A configured label printer shows the button only where the source can print.
    lv_subject_set_int(helix::label_printer_configured_subject(), 1);
    auto source =
        std::make_shared<FakeSource>(full ? helix::full_spool_source_caps() : SpoolSourceCaps{});
    helix::test::OverlayNavScope nav(test_screen());
    helix::ui::SpoolEditOverlay modal;
    REQUIRE(modal.show_for_source(test_screen(), spool_of(3, 900), source));
    settle(*this);
    for (const char* name : {"field_price_column", "row_print_label"}) {
        CAPTURE(name);
        lv_obj_t* w = lv_obj_find_by_name(modal.get_root(), name);
        REQUIRE(w != nullptr);
        CHECK(lv_obj_is_hidden(w) == !full);
    }
    modal.close();
    settle(*this);
    lv_subject_set_int(helix::label_printer_configured_subject(), 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool edit: an unknown weight is an empty field, and saving leaves it unknown",
                 "[spool_source][edit_modal]") {
    // Nothing typed keeps it unknown; a typed weight is what is saved.
    const bool typed = GENERATE(false, true);
    CAPTURE(typed);
    auto source = std::make_shared<FakeSource>(SpoolSourceCaps{});
    helix::test::OverlayNavScope nav(test_screen());
    helix::ui::SpoolEditOverlay modal;
    SpoolInfo spool = spool_of(5, SpoolInfo::kRemainingUnknown);
    spool.initial_weight_g = 1000;
    REQUIRE(modal.show_for_source(test_screen(), spool, source));
    settle(*this);
    const auto field = [&](const char* name) {
        lv_obj_t* w = lv_obj_find_by_name(modal.get_root(), name);
        REQUIRE(w != nullptr);
        return w;
    };

    lv_obj_t* remaining = field("field_remaining");
    CHECK(std::string(lv_textarea_get_text(remaining)).empty());
    CHECK(std::string(lv_textarea_get_placeholder_text(remaining)) != "-1");
    CHECK(ui_spool_canvas_get_fill_level(field("spool_preview")) == Catch::Approx(1.0f));

    lv_obj_t* edited = field(typed ? "field_remaining" : "field_comment");
    lv_textarea_set_text(edited, typed ? "640" : "From a drawer");
    lv_obj_send_event(edited, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_send_event(field("btn_spool_save"), LV_EVENT_CLICKED, nullptr);
    settle(*this);

    REQUIRE(source->edits.size() == 1);
    const SpoolInfo& saved = source->edits[0].second;
    if (typed) {
        CHECK(saved.remaining_weight_g == 640.0);
    } else {
        CHECK_FALSE(saved.remaining_known());
        CHECK(saved.comment == "From a drawer");
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool list: an unknown weight reads Unknown, never -1 g or 0 g",
                 "[spool_source][spoolman_list_view]") {
    helix::ui::SpoolmanListView view;
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    view.setup(container);
    view.populate({spool_of(1, 750), spool_of(2, SpoolInfo::kRemainingUnknown), spool_of(3, 388)},
                  0);
    process_lvgl(50);

    const auto row_text = [&](int id, const char* label) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
            lv_obj_t* row = lv_obj_get_child(container, i);
            if (!lv_obj_is_hidden(row) &&
                static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(row))) == id) {
                return text_of(lv_obj_find_by_name(row, label));
            }
        }
        return std::string("<no row>");
    };
    CHECK(row_text(1, "weight_text") == "750 g");
    CHECK(row_text(1, "percent_text") == "75%");
    // Rounded to the nearest, as the lane editor's picker states it.
    CHECK(row_text(3, "percent_text") == "39%");
    CHECK(row_text(2, "weight_text") != "-1 g");
    CHECK(row_text(2, "weight_text") != "0 g");
    CHECK(row_text(2, "weight_text") == "Unknown");
    CHECK(row_text(2, "percent_text").empty());
}

namespace {

/// A printer with the registry: the tag controller reads a producer's status and its calls
/// reach the producer.
struct RegistryPrinter {
    helix::mock::LanetagMockProducer producer;
    /// How many times the registry's spools were read.
    int reads = 0;

    RegistryPrinter() {
        std::ifstream in(helix::test::golden_path("lanetag/1.x", "registry-edit-merges"));
        const json v = json::parse(in, nullptr, false);
        json db = v["registry_before"];
        json second = db["spool_3"];
        second["id"] = "4";
        second["location"] = "Dry box";
        second["used_weight"] = 400;
        db["spool_4"] = second;
        json unweighed = db["spool_3"];
        unweighed["id"] = "5";
        unweighed["initial_weight"] = nullptr;
        unweighed["used_weight"] = 0;
        unweighed["filament"]["weight"] = nullptr;
        db["spool_5"] = unweighed;
        db["meta"]["next_id"] = 6;
        producer.seed({{"registry", "active"}, {"contract", "1.1"}});
        producer.seed_registry(db);
        connect();
    }
    /// The printer is discovered: its session starts, in place of any before it.
    void connect() {
        helix::detach_registry_source();
        st::controller().attach(
            [this](const std::string& method, const json& params,
                   std::function<void(const json&)> ok,
                   std::function<void(const std::string&)> fail) {
                const std::string endpoint = method.substr(method.rfind('.') + 1);
                reads += endpoint == "spools" ? 1 : 0;
                const auto reply = producer.call(endpoint, params);
                if (reply.ok) {
                    ok(reply.result);
                } else {
                    fail(reply.error);
                }
            },
            [](int, const st::Scan&,
               std::function<void(std::optional<helix::lane_tags::SpoolRef>)>) {});
        helix::attach_registry_source([](st::Call call, json params,
                                         helix::RegistrySpoolSource::Reply ok,
                                         std::function<void(const std::string&)> fail) {
            st::controller().request(call, std::move(params), std::move(ok), std::move(fail));
        });
        push();
    }
    ~RegistryPrinter() {
        helix::detach_registry_source();
        st::controller().detach();
    }
    void push() {
        st::controller().update_from_status({{"lanetag_klipper", producer.status()}});
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool source: a printer with the registry and no Spoolman gets the registry",
                 "[spool_source][panel]") {
    RegistryPrinter printer;
    CHECK(st::spool_source_kind() == helix::SpoolSourceKind::Registry);
    // The panel's openers bind to this subject by name.
    lv_subject_t* available = lv_xml_get_subject(nullptr, "spool_source_available");
    REQUIRE(available != nullptr);
    CHECK(lv_subject_get_int(available) == 1);
    const std::shared_ptr<ISpoolSource> source = helix::current_spool_source();
    REQUIRE(source != nullptr);
    CHECK_FALSE(source->caps().catalog);
    CHECK_FALSE(source->caps().server);
    CHECK_FALSE(source->caps().active_spool);

    // The printer's own tracker takes the registry over: Spoolman is configured.
    printer.producer.set_registry_mode(helix::mock::LanetagMockProducer::RegistryMode::Spoolman);
    printer.push();
    CHECK(st::spool_source_kind() == helix::SpoolSourceKind::None);
    CHECK(lv_subject_get_int(available) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool panel: an open panel follows the registry after a menu and a reconnect",
                 "[spool_source][panel]") {
    RegistryPrinter printer;
    SpoolmanPanel& panel = get_global_spoolman_panel();
    panel.init_subjects();
    panel.register_callbacks();
    REQUIRE(panel.create(test_screen()) != nullptr);
    panel.on_activate();
    settle(*this);
    lv_obj_t* list = lv_obj_find_by_name(panel.get_panel(), "spool_list");
    REQUIRE(list != nullptr);
    const auto row_of = [&](int id) -> lv_obj_t* {
        for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
            lv_obj_t* child = lv_obj_get_child(list, i);
            if (!lv_obj_is_hidden(child) &&
                reinterpret_cast<intptr_t>(lv_obj_get_user_data(child)) == id) {
                return child;
            }
        }
        return nullptr;
    };
    REQUIRE(row_of(3) != nullptr);
    REQUIRE(row_of(4) != nullptr);
    REQUIRE(row_of(5) != nullptr);
    // The registry adds spools by hand, so Add shows; the server settings belong to Spoolman.
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(panel.get_panel(), "btn_add_spool")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(panel.get_panel(), "btn_spoolman_settings")));

    SECTION("a row's menu was opened and closed") {
        lv_obj_send_event(row_of(3), LV_EVENT_CLICKED, nullptr);
        settle(*this);
        REQUIRE(widget("context_menu") != nullptr);
        // The registry sets no active spool, prints no labels and copies no spools.
        for (const char* gone : {"btn_set_active", "btn_print_label", "btn_duplicate"}) {
            CAPTURE(gone);
            REQUIRE(widget(gone) != nullptr);
            CHECK(lv_obj_is_hidden(widget(gone)));
        }
        CHECK_FALSE(lv_obj_is_hidden(widget("btn_edit")));
    }
    SECTION("the printer reconnected") {
        printer.connect();
        settle(*this);
    }
    printer.producer.call("spool_delete", {{"id", "5"}});
    printer.push();
    settle(*this);
    CHECK(row_of(5) == nullptr);
    CHECK(row_of(3) != nullptr);

    panel.on_deactivating(DeactivateReason::NavigateAway);
    const int reads_when_closed = printer.reads;
    printer.connect();
    printer.producer.call("spool_delete", {{"id", "4"}});
    printer.push();
    settle(*this);
    CHECK(printer.reads == reads_when_closed);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool panel: one destroyed while open hears of no new registry session",
                 "[spool_source][panel][lifetime]") {
    RegistryPrinter printer;
    // Its storage is overwritten once it is gone, so a call into it cannot end early and pass:
    // every flag reads true and every pointer is bad.
    alignas(SpoolmanPanel) static std::array<std::byte, sizeof(SpoolmanPanel)> storage;
    auto* panel = new (storage.data()) SpoolmanPanel();
    panel->init_subjects();
    panel->register_callbacks();
    REQUIRE(panel->create(test_screen()) != nullptr);
    panel->on_activate();
    settle(*this);
    REQUIRE(printer.reads > 0);
    panel->~SpoolmanPanel();
    storage.fill(std::byte{0x01});

    const int reads_when_destroyed = printer.reads;
    printer.connect();
    settle(*this);
    CHECK(printer.reads == reads_when_destroyed);
}

namespace {

/// The spool editor over a navigation stack, on a source the test controls.
struct SpoolEditPanelFixture : LVGLUITestFixture {
    helix::test::OverlayNavScope nav{test_screen()};
    std::shared_ptr<FakeSource> source = std::make_shared<FakeSource>(SpoolSourceCaps{});
    helix::ui::SpoolEditOverlay panel;
    std::vector<bool> completions;

    SpoolEditPanelFixture() {
        panel.set_completion_callback([this](bool saved) { completions.push_back(saved); });
    }
    ~SpoolEditPanelFixture() override {
        if (panel.is_visible()) {
            panel.close();
        }
    }
    void open(int id) {
        REQUIRE(panel.show_for_source(test_screen(), spool_of(id, 800), source));
        settle(*this);
    }
    lv_obj_t* field(const char* name) {
        return lv_obj_find_by_name(panel.get_root(), name);
    }
    void type(const char* name, const char* text) {
        lv_textarea_set_text(field(name), text);
        lv_obj_send_event(field(name), LV_EVENT_VALUE_CHANGED, nullptr);
    }
    void tap_save() {
        lv_obj_send_event(field("btn_spool_save"), LV_EVENT_CLICKED, nullptr);
        settle(*this);
    }
};

} // namespace

TEST_CASE_METHOD(
    SpoolEditPanelFixture,
    "Spool edit: a failed save keeps the panel open with what was typed, and a retry saves",
    "[spool_source][edit_modal]") {
    open(4);
    type("field_location", "Shelf B");
    source->answer = FakeSource::Answer::Fail;
    tap_save();
    REQUIRE(panel.is_visible());
    CHECK(std::string(lv_textarea_get_text(field("field_location"))) == "Shelf B");
    CHECK(completions.empty());

    source->answer = FakeSource::Answer::Ok;
    tap_save();
    CHECK(source->edits.size() == 2);
    CHECK(source->edits.back().second.location == "Shelf B");
    CHECK_FALSE(panel.is_visible());
    REQUIRE(completions.size() == 1);
    CHECK(completions[0]);
}

TEST_CASE_METHOD(SpoolEditPanelFixture, "Spool edit: a second tap on Save sends one edit",
                 "[spool_source][edit_modal]") {
    open(4);
    type("field_location", "Shelf B");
    source->answer = FakeSource::Answer::Hold;
    tap_save();
    tap_save();
    CHECK(source->edits.size() == 1);
}

TEST_CASE_METHOD(
    SpoolEditPanelFixture,
    "Spool edit: an answer that arrives for an earlier spool leaves the open one alone",
    "[spool_source][edit_modal]") {
    open(4);
    type("field_location", "Shelf B");
    source->answer = FakeSource::Answer::Hold;
    tap_save();
    REQUIRE(source->held_ok.size() == 1);

    // The panel goes away mid-save and opens again for another spool.
    panel.close();
    settle(*this);
    source->answer = FakeSource::Answer::Ok;
    open(9);
    CHECK(std::string(lv_textarea_get_text(field("field_location"))).empty()); // not 4's
    type("field_comment", "second spool, unsaved");

    source->held_ok[0]();
    settle(*this);

    REQUIRE(panel.is_visible());
    CHECK(std::string(lv_textarea_get_text(field("field_comment"))) == "second spool, unsaved");
    CHECK(source->edits.size() == 1);
    // The first spool's save still reports, so the list refreshes.
    CHECK(std::count(completions.begin(), completions.end(), true) == 1);
}

TEST_CASE_METHOD(SpoolEditPanelFixture,
                 "Spool edit: a save answered while the panel is covered closes it",
                 "[spool_source][edit_modal]") {
    open(4);
    type("field_location", "Shelf B");
    source->answer = FakeSource::Answer::Hold;
    tap_save();
    REQUIRE(source->held_ok.size() == 1);
    lv_obj_t* editor = panel.get_root();

    // A print starts: another panel covers the editor before the answer comes.
    lv_obj_t* cover = lv_obj_create(test_screen());
    NavigationManager::instance().register_overlay_instance(cover, nullptr);
    NavigationManager::instance().push_overlay(cover);
    settle(*this);
    REQUIRE_FALSE(panel.is_visible());

    source->held_ok[0]();
    settle(*this);
    CHECK_FALSE(helix::nav::is_in_stack(editor));
    REQUIRE(completions.size() == 1);
    CHECK(completions[0]);

    // Nothing is left stuck: the next open saves again.
    source->answer = FakeSource::Answer::Ok;
    open(4);
    type("field_location", "Shelf C");
    tap_save();
    CHECK(source->edits.size() == 2);
}

TEST_CASE_METHOD(SpoolEditPanelFixture,
                 "Spool edit: a navigation bar tap with edits asks first, and Discard goes there",
                 "[spool_source][edit_modal]") {
    lv_obj_t* tab = lv_button_create(test_screen());
    auto* tap = lv_xml_get_event_cb(nullptr, "on_nav_clicked");
    REQUIRE(tap != nullptr);
    static const char kHome[] = "0"; // NOLINT: LVGL keeps the pointer
    lv_obj_add_event_cb(tab, tap, LV_EVENT_CLICKED, const_cast<char*>(kHome));
    const auto press_tab = [&] {
        lv_obj_send_event(tab, LV_EVENT_CLICKED, nullptr);
        settle(*this);
    };

    open(4);
    press_tab(); // no edits: the tap goes straight through
    CHECK_FALSE(panel.is_visible());

    open(4);
    type("field_location", "Shelf B");
    press_tab();
    CHECK(panel.is_visible()); // the discard question is up
    CHECK(lv_obj_find_by_name(lv_screen_active(), "btn_secondary") != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(lv_screen_active(), "btn_secondary"), LV_EVENT_CLICKED,
                      nullptr); // Cancel: keep editing
    settle(*this);
    CHECK(panel.is_visible());
    CHECK(std::string(lv_textarea_get_text(field("field_location"))) == "Shelf B");

    press_tab();
    lv_obj_send_event(lv_obj_find_by_name(lv_screen_active(), "btn_primary"), LV_EVENT_CLICKED,
                      nullptr); // Discard
    settle(*this);
    CHECK_FALSE(panel.is_visible());
    CHECK(source->edits.empty());
}

namespace {

/// A panel that opens by itself (a fault), as the navigation manager sees one.
class UnaskedCover : public IPanelLifecycle {
  public:
    bool unasked = true;
    void on_activate() override {}
    void on_deactivate(DeactivateReason) override {}
    const char* get_name() const override {
        return "unasked_cover";
    }
    bool opens_unasked() const override {
        return unasked;
    }
};

} // namespace

TEST_CASE_METHOD(
    SpoolEditPanelFixture,
    "Spool edit: a panel that opened by itself leaves the discard question to its form",
    "[spool_source][edit_modal]") {
    UnaskedCover fault;
    const auto cover_form = [&] {
        lv_obj_t* cover = lv_obj_create(test_screen());
        NavigationManager::instance().register_overlay_instance(cover, &fault);
        NavigationManager::instance().push_overlay(cover);
        settle(*this);
        return cover;
    };
    const auto press = [&](const char* name) {
        lv_obj_t* w = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(w != nullptr);
        lv_obj_send_event(w, LV_EVENT_CLICKED, nullptr);
        settle(*this);
    };

    SECTION("Discard closes the form, not the fault above it") {
        open(4);
        type("field_location", "Shelf B");
        lv_obj_t* editor = panel.get_root();
        NavigationManager::instance().mark_user_back();
        NavigationManager::instance().go_back();
        settle(*this);
        lv_obj_t* cover = cover_form();
        press("btn_primary"); // Discard
        CHECK_FALSE(helix::nav::is_in_stack(editor));
        CHECK(helix::nav::is_in_stack(cover));
    }

    SECTION("a navigation bar tap over the fault, or over the form's own color page, asks about "
            "the form below it") {
        fault.unasked = GENERATE(true, false);
        lv_obj_t* tab = lv_button_create(test_screen());
        static const char kHome[] = "0"; // NOLINT: LVGL keeps the pointer
        lv_obj_add_event_cb(tab, lv_xml_get_event_cb(nullptr, "on_nav_clicked"), LV_EVENT_CLICKED,
                            const_cast<char*>(kHome));
        open(4);
        type("field_location", "Shelf B");
        lv_obj_t* editor = panel.get_root();
        cover_form();
        lv_obj_send_event(tab, LV_EVENT_CLICKED, nullptr);
        settle(*this);
        CHECK(helix::nav::is_in_stack(editor)); // the question is up, nothing moved
        press("btn_primary");
        CHECK_FALSE(helix::nav::is_in_stack(editor));
    }

    SECTION("a panel the disconnected printer declines leaves the form asking") {
        lv_subject_set_int(
            get_printer_state().network_state().get_printer_connection_state_subject(),
            static_cast<int>(helix::ConnectionState::DISCONNECTED));
        lv_obj_t* tab = lv_button_create(test_screen());
        static const char kControls[] = "2"; // NOLINT: LVGL keeps the pointer
        lv_obj_add_event_cb(tab, lv_xml_get_event_cb(nullptr, "on_nav_clicked"), LV_EVENT_CLICKED,
                            const_cast<char*>(kControls));
        open(4);
        type("field_location", "Shelf B");
        lv_obj_t* editor = panel.get_root();
        lv_obj_send_event(tab, LV_EVENT_CLICKED, nullptr);
        settle(*this);
        press("btn_primary"); // Discard: nowhere to go
        CHECK(helix::nav::is_in_stack(editor));
        lv_obj_send_event(tab, LV_EVENT_CLICKED, nullptr);
        settle(*this);
        CHECK(lv_obj_find_by_name(lv_screen_active(), "btn_primary") != nullptr); // asking again
    }
}

TEST_CASE_METHOD(SpoolEditPanelFixture,
                 "Spool edit: Back with edits asks first, and without edits ends the edit unsaved",
                 "[spool_source][edit_modal]") {
    open(4);
    NavigationManager::instance().mark_user_back();
    NavigationManager::instance().go_back();
    settle(*this);
    CHECK_FALSE(panel.is_visible());
    REQUIRE(completions.size() == 1);
    CHECK_FALSE(completions[0]);

    open(4);
    type("field_location", "Shelf B");
    NavigationManager::instance().mark_user_back();
    NavigationManager::instance().go_back();
    settle(*this);
    CHECK(panel.is_visible()); // the discard question is up
    CHECK(std::string(lv_textarea_get_text(field("field_location"))) == "Shelf B");
    CHECK(completions.size() == 1);
}
