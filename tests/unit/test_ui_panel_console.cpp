// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_panel_console.cpp
 * @brief Unit tests for ConsolePanel G-code history functionality
 *
 * Tests the static helpers that parse G-code console entries as pure C++, and
 * the overlay's input and history list over the mock printer.
 */

#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_cache_registry.h"
#include "printer_state.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// Tap-to-paste tests call the real ConsolePanel::find_entry_by_id.
// ui_panel_console.o is linked into the test binary
// (it is absent from the TEST_APP_OBJS filter-out list in mk/tests.mk).
#include "ui_panel_console.h"

// The pure line decisions under test, shared by the console overlay and the
// home console tile.
#include "console_line.h"

namespace {

const auto parse_html_spans = &helix::ui::parse_console_html_spans;
} // namespace

// Command History Buffer Tests

TEST_CASE("Console: Up and Down walk the history cursor and stop at its ends",
          "[ui][command_history]") {
    const auto step = &ConsolePanel::next_history_index;
    // From the typed input (-1), Up reaches the newest command, then older ones.
    CHECK(step(-1, 3, LV_KEY_UP) == 0);
    CHECK(step(1, 3, LV_KEY_UP) == 2);
    CHECK(step(2, 3, LV_KEY_UP) == std::nullopt);  // the oldest
    CHECK(step(-1, 0, LV_KEY_UP) == std::nullopt); // no history
    // Down returns toward the typed input and stops there.
    CHECK(step(2, 3, LV_KEY_DOWN) == 1);
    CHECK(step(0, 3, LV_KEY_DOWN) == -1);
    CHECK(step(-1, 3, LV_KEY_DOWN) == std::nullopt);
    CHECK(step(0, 3, LV_KEY_ENTER) == std::nullopt);
}

// HTML spans

namespace {

/// parse_html_spans() as one string: segments joined by '|', a colored one as "class:text".
std::string spans(const std::string& line) {
    std::string out;
    for (const auto& seg : parse_html_spans(line)) {
        if (!out.empty()) {
            out += '|';
        }
        out += seg.color_class.empty() ? seg.text : seg.color_class + ":" + seg.text;
    }
    return out;
}

} // namespace

TEST_CASE("Console: parse_html_spans() splits a line into coloured segments", "[ui][html_parse]") {
    struct Case {
        const char* line;
        const char* segments;
    };
    for (const Case& c : {
             Case{"Hello world", "Hello world"},
             Case{"lane1: <span class=success--text>LOCKED</span> done",
                  "lane1: |success:LOCKED| done"},
             Case{"<span class=success--text>OK</span><span class=error--text>FAIL</span>",
                  "success:OK|error:FAIL"},
             Case{"<span class=info--text>b</span>", "info:b"},
             Case{"<span class=warning--text>c</span>", "warning:c"},
             Case{"<span class=success--text>line1\nline2</span>", "success:line1\nline2"},
             // Real AFC output.
             Case{"lane1 tool cmd: T0  <span class=success--text>LOCKED</span>"
                  "<span class=success--text> AND LOADED</span>",
                  "lane1 tool cmd: T0  |success:LOCKED|success: AND LOADED"},
             // An empty span is dropped; no '>' leaves the rest plain; no </span>
             // still colors the content; an unknown class parses plain; quotes match.
             Case{"<span class=success--text></span>", ""},
             Case{"<span class=success--text", "<span class=success--text"},
             Case{"<span class=success--text>content", "success:content"},
             Case{"<span class=unknown--text>text</span>", "text"},
             Case{"<span class=\"success--text\">OK</span>", "success:OK"},
         }) {
        CAPTURE(c.line);
        CHECK(spans(c.line) == c.segments);
    }
}

// Tap-to-Paste: entry id resolution
//
// These exercise the REAL ConsolePanel::find_entry_by_id, not a replica. The
// function is static and takes the container, so no panel instance is built.

namespace {} // namespace

// The overlay: input and history list

using namespace helix;

namespace {

/// The mock printer as the app's globals, so the console fetches its stored history.
struct ConsoleOverlayFx : LVGLUITestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::unique_ptr<MoonrakerAPIMock> api;
    helix::IMoonrakerAPI* previous_api = nullptr;
    helix::IMoonrakerClient* previous_client = nullptr;

    ConsoleOverlayFx() {
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, get_printer_state());
        previous_api = get_moonraker_api();
        previous_client = get_moonraker_client();
        set_moonraker_api(api.get());
        set_moonraker_client(&client);
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
    }

    ~ConsoleOverlayFx() override {
        helix::PrinterCacheRegistry::instance().invalidate_all();
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        set_moonraker_client(previous_client);
        set_moonraker_api(previous_api);
        client.stop_temperature_simulation();
        client.disconnect();
    }

    lv_obj_t* open() {
        REQUIRE(get_global_console_panel().show(lv_screen_active()));
        // The push, then the fetched history's own deferral.
        for (int i = 0; i < 3; ++i) {
            helix::ui::UpdateQueue::instance().drain();
        }
        lv_obj_t* root = get_global_console_panel().get_root();
        REQUIRE(root != nullptr);
        return root;
    }
};

lv_obj_t* named(lv_obj_t* root, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(root, name);
    REQUIRE(obj != nullptr);
    return obj;
}

/// Every console line as drawn, oldest first: a plain label's text, or a
/// spangroup's spans joined (the timestamped and colored render).
std::vector<std::string> console_lines(lv_obj_t* root) {
    lv_obj_t* container = named(root, "console_container");
    std::vector<std::string> out;
    const uint32_t n = lv_obj_get_child_count(container);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* row = lv_obj_get_child(container, static_cast<int32_t>(i));
        if (lv_obj_check_type(row, &lv_label_class)) {
            out.emplace_back(lv_label_get_text(row));
        } else if (lv_obj_check_type(row, &lv_spangroup_class)) {
            std::string text;
            const uint32_t spans = lv_spangroup_get_span_count(row);
            for (uint32_t s = 0; s < spans; ++s) {
                text += lv_span_get_text(lv_spangroup_get_child(row, static_cast<int32_t>(s)));
            }
            out.push_back(text);
        }
    }
    return out;
}

bool any_line_contains(const std::vector<std::string>& lines, const std::string& needle) {
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) {
        return line.find(needle) != std::string::npos;
    });
}

/// Records every error notification for the life of the scope.
struct ErrorToasts {
    std::vector<std::string> seen;
    ErrorToasts() {
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& msg) { seen.push_back(msg); });
    }
    ~ErrorToasts() {
        helix::ui::set_test_notification_error_hook(nullptr);
    }
};

/// Type @p command and press Enter on a printer that is up, so the send reaches the client.
void type_and_send(lv_obj_t* root, const char* command) {
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    lv_obj_t* input = named(root, "gcode_input");
    lv_textarea_set_text(input, command);
    lv_obj_send_event(input, LV_EVENT_READY, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(
    ConsoleOverlayFx,
    "Console: Enter sends the typed command, Up recalls it, history hides the empty state",
    "[ui][console_overlay]") {
    lv_obj_t* root = open();
    lv_obj_t* input = named(root, "gcode_input");
    CHECK(lv_obj_is_hidden(named(root, "empty_state")));

    for (const char* cmd : {"M105", "M114"}) {
        lv_textarea_set_text(input, cmd);
        lv_obj_send_event(input, LV_EVENT_READY, nullptr);
        CHECK(std::string(lv_textarea_get_text(input)).empty());
    }
    // One Up press is one step back: the newest command first.
    uint32_t up = LV_KEY_UP;
    lv_obj_send_event(input, LV_EVENT_KEY, &up);
    CHECK(std::string(lv_textarea_get_text(input)) == "M114");
    lv_obj_send_event(input, LV_EVENT_KEY, &up);
    CHECK(std::string(lv_textarea_get_text(input)) == "M105");

    // Reopened over a full history, the rebuilt list does not show its empty state.
    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    root = open();
    CHECK(lv_obj_is_hidden(named(root, "empty_state")));
}

TEST_CASE_METHOD(ConsoleOverlayFx,
                 "Console: a typed command gets the macro timeout, not the 60 s default",
                 "[ui][console_overlay]") {
    lv_obj_t* root = open();
    type_and_send(root, "AFC_ACE_CALIBRATE");
    REQUIRE(client.call_count("printer.gcode.script") == 1);
    CHECK(client.last_send_timeout_ms() == 300000);
}

TEST_CASE_METHOD(ConsoleOverlayFx,
                 "Console: a timed-out command is still running, so it gets a console "
                 "line and no error toast",
                 "[ui][console_overlay]") {
    lv_obj_t* root = open();
    ErrorToasts toasts;
    client.fail_next("printer.gcode.script",
                     MoonrakerError::timeout("printer.gcode.script", 300000));
    type_and_send(root, "AFC_ACE_CALIBRATE");
    REQUIRE(client.call_count("printer.gcode.script") == 1);

    CHECK(toasts.seen.empty());
    CHECK(any_line_contains(console_lines(root), "Still running; no reply after 5 min"));
}

namespace {

/// The newest tappable command line that lies wholly inside the visible log.
lv_obj_t* visible_command_line(lv_obj_t* container) {
    lv_area_t view;
    lv_obj_get_coords(container, &view);
    for (int32_t i = static_cast<int32_t>(lv_obj_get_child_count(container)) - 1; i >= 0; --i) {
        lv_obj_t* row = lv_obj_get_child(container, i);
        lv_area_t a;
        lv_obj_get_coords(row, &a);
        if (lv_obj_is_clickable(row) && a.y1 >= view.y1 && a.y2 <= view.y2) {
            return row;
        }
    }
    return nullptr;
}

struct VirtualPointer {
    VirtualPointer() {
        UITest::init(lv_screen_active());
    }
    ~VirtualPointer() {
        UITest::cleanup();
    }
};

/// Every scroll offset @p container passes through while this is alive, so a
/// jump shows even when a newer line pulls the log back to the bottom later.
struct ScrollTrace {
    lv_obj_t* container;
    std::vector<int32_t> offsets;
    explicit ScrollTrace(lv_obj_t* c) : container(c) {
        lv_obj_add_event_cb(container, on_scroll, LV_EVENT_SCROLL, this);
    }
    ~ScrollTrace() {
        lv_obj_remove_event_cb_with_user_data(container, on_scroll, this);
    }
    static void on_scroll(lv_event_t* e) {
        auto* self = static_cast<ScrollTrace*>(lv_event_get_user_data(e));
        self->offsets.push_back(lv_obj_get_scroll_y(self->container));
    }
};

} // namespace

TEST_CASE_METHOD(ConsoleOverlayFx,
                 "Console: tapping a sent command leaves the log where it was (#2270)",
                 "[ui][console_overlay][console]") {
    lv_obj_t* root = open();
    for (int i = 0; i < 24; ++i) {
        type_and_send(root, ("M117 line " + std::to_string(i)).c_str());
    }
    process_lvgl(600);
    // Drawn once, as on screen: LVGL restyles a widget for a state change only
    // after the widget has been rendered.
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(nullptr);
    lv_obj_t* container = named(root, "console_container");
    const int32_t bottom = lv_obj_get_scroll_y(container);
    // The log overflows and sits on its newest line, timestamped (a spangroup per line).
    REQUIRE(bottom > 100);
    lv_obj_t* line = visible_command_line(container);
    REQUIRE(line != nullptr);
    REQUIRE(lv_obj_check_type(line, &lv_spangroup_class));

    VirtualPointer pointer;
    ScrollTrace trace(container);
    lv_area_t a;
    lv_obj_get_coords(line, &a);
    // Each step runs the layout pass the next frame would, so a size change the
    // press set off shows up before the check, not at some later frame.
    REQUIRE(UITest::press_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2));
    REQUIRE(lv_obj_has_state(line, LV_STATE_PRESSED));
    lv_obj_update_layout(container);
    CHECK(trace.offsets.empty());
    CHECK(lv_obj_get_scroll_y(container) == bottom);

    REQUIRE(UITest::release());
    lv_obj_update_layout(container);
    process_lvgl(100);
    CHECK(trace.offsets.empty());
    CHECK(lv_obj_get_scroll_y(container) == bottom);
    CHECK(std::string(lv_textarea_get_text(named(root, "gcode_input"))).rfind("M117 line ", 0) ==
          0);
}
