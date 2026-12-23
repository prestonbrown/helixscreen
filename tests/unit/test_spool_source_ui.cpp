// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the spool panel's surfaces show for a source: the menu and edit modal leave out what
// the source cannot do, a weight the source does not state reads as unknown, and the panel
// lists a printer's registry spools without Spoolman.

#include "ui_panel_spoolman.h"
#include "ui_spool_canvas.h"
#include "ui_spoolman_context_menu.h"
#include "ui_spoolman_edit_modal.h"
#include "ui_spoolman_list_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/golden_json.h"
#include "core/update_queue.h"
#include "label_printer_settings.h"
#include "mock/lanetag_mock_producer.h"
#include "panel_lifecycle.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"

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
    void edit(const SpoolInfo& was, const SpoolInfo& edited, Done ok, Fail) override {
        edits.emplace_back(was, edited);
        ok();
    }
    void archive(int, Done ok, Fail) override {
        ok();
    }
    void remove(int, Done ok, Fail) override {
        ok();
    }
    std::vector<std::pair<SpoolInfo, SpoolInfo>> edits;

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

TEST_CASE_METHOD(LVGLUITestFixture, "Spool menu: items the source cannot do are left out",
                 "[spool_source][context_menu]") {
    const bool full = GENERATE(false, true);
    CAPTURE(full);
    helix::ui::SpoolmanContextMenu menu;
    SpoolInfo spool = spool_of(3, 900);
    spool.price = 24.5;
    REQUIRE(menu.show_for_spool(test_screen(), spool, test_screen(), true, "EUR",
                                full ? helix::full_spool_source_caps() : SpoolSourceCaps{}));
    const auto hidden = [](const char* name) {
        CAPTURE(name);
        lv_obj_t* w = widget(name);
        REQUIRE(w != nullptr);
        return lv_obj_is_hidden(w);
    };
    for (const char* optional :
         {"btn_set_active", "btn_print_label", "btn_duplicate", "spool_price_label"}) {
        CAPTURE(optional);
        CHECK(hidden(optional) == !full);
    }
    if (!full)
        CHECK(hidden("btn_next_load"));
    for (const char* kept : {"btn_edit", "btn_archive", "btn_delete"})
        CHECK_FALSE(hidden(kept));
    menu.hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Spool edit: the price field and Print Label follow what the source can do",
                 "[spool_source][edit_modal]") {
    const bool full = GENERATE(false, true);
    CAPTURE(full);
    // A configured label printer shows the button only where the source can print.
    lv_subject_set_int(helix::label_printer_configured_subject(), 1);
    auto source =
        std::make_shared<FakeSource>(full ? helix::full_spool_source_caps() : SpoolSourceCaps{});
    helix::ui::SpoolEditModal modal;
    REQUIRE(modal.show_for_source(test_screen(), spool_of(3, 900), source));
    settle(*this);
    for (const char* name : {"field_price_column", "row_print_label"}) {
        CAPTURE(name);
        lv_obj_t* w = lv_obj_find_by_name(modal.dialog(), name);
        REQUIRE(w != nullptr);
        CHECK(lv_obj_is_hidden(w) == !full);
    }
    modal.hide();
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
    helix::ui::SpoolEditModal modal;
    SpoolInfo spool = spool_of(5, SpoolInfo::kRemainingUnknown);
    spool.initial_weight_g = 1000;
    REQUIRE(modal.show_for_source(test_screen(), spool, source));
    settle(*this);
    const auto field = [&](const char* name) {
        lv_obj_t* w = lv_obj_find_by_name(modal.dialog(), name);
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
    lv_obj_send_event(field("btn_primary"), LV_EVENT_CLICKED, nullptr);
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
