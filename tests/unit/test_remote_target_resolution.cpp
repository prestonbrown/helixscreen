// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Target resolution for `helix-screen ctl`: the locators `ls` prints, which widget a
// name or a row resolves to, and whether a tap would reach it.

#include "ui_modal.h"
#include "ui_obj_flags.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_wake_request.h"
#include "remote_client.h"
#include "remote_control_server.h"
#include "screen_hide_hold.h"
#include "widget_resolution.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// --- locator and name tokens ---------------------------------------------

TEST_CASE("ctl target: a token is a path, an indexed name or a plain name", "[remote][ctl]") {
    struct Row {
        const char* token;
        bool path;
        const char* name; // of an indexed name, else nullptr
        int index;
    };
    const Row rows[] = {
        // The shapes `ls` prints, usable without remembering '@'. The root prefix is
        // what makes a path: its segments may be words, widget names never contain '/'.
        {"s/0", true, nullptr, 0},
        {"t/1/2/3/4/5", true, nullptr, 0},
        {"s/15/toggle[1]", true, nullptr, 0},
        {"s/main/list/row_theme/toggle", true, nullptr, 0},
        // Real widget names, none of which may resolve as a child index.
        {"swatch_0", false, nullptr, 0},
        {"slot_grid", false, nullptr, 0},
        {"theme_swatch_grid", false, nullptr, 0},
        {"s", false, nullptr, 0},
        {"t", false, nullptr, 0},
        {"", false, nullptr, 0},
        {"s/", false, nullptr, 0},
        {"s//1", false, nullptr, 0},
        {"s/1/", false, nullptr, 0},
        {"x/1", false, nullptr, 0},
        {"s/1 /2", false, nullptr, 0},
        {"row_*", false, nullptr, 0},
        {"toggle", false, nullptr, 0},
        {"toggle[3]", false, "toggle", 3},
        {"row_a[0]", false, "row_a", 0},
        // Malformed suffixes stay whole names, never silently index 0.
        {"toggle[", false, nullptr, 0},
        {"toggle[]", false, nullptr, 0},
        {"toggle[x]", false, nullptr, 0},
        {"toggle[-1]", false, nullptr, 0},
        {"toggle[1", false, nullptr, 0},
        {"[1]", false, nullptr, 0},
    };
    for (const auto& r : rows) {
        CAPTURE(r.token);
        CHECK(helix::is_bare_path(r.token) == r.path);
        if (r.path) {
            continue; // a path is resolved as one before its segments are read
        }
        std::string name = "untouched";
        int index = -1;
        REQUIRE(helix::parse_indexed_name(r.token, name, index) == (r.name != nullptr));
        CHECK(name == (r.name ? r.name : "untouched"));
        if (r.name) {
            CHECK(index == r.index);
        }
    }
}

// --- readable paths: emit and resolve -----------------------------------
//
// The locator `ls` prints is the only thing a human retypes, so it emits names
// rather than child indices. These pin both halves: what path_of() writes, and
// that resolve_path() reads its own output back to the same widget.

namespace {

// A settings-page shape: named scaffolding, two same-named toggles under one
// parent (the case an index suffix exists for), and an unnamed container that
// has to fall back to a numeric segment.
struct PathTree {
    lv_obj_t* main_content;
    lv_obj_t* settings_list;
    lv_obj_t* row_theme;
    lv_obj_t* theme_toggle;
    lv_obj_t* toggle_a;
    lv_obj_t* toggle_b;
    lv_obj_t* unnamed_box;
    lv_obj_t* deep_label;
};

PathTree build_path_tree(lv_obj_t* screen) {
    PathTree t{};
    t.main_content = lv_obj_create(screen);
    lv_obj_set_name(t.main_content, "main_content");

    t.settings_list = lv_obj_create(t.main_content);
    lv_obj_set_name(t.settings_list, "settings_list");

    t.row_theme = lv_obj_create(t.settings_list);
    lv_obj_set_name(t.row_theme, "row_theme");
    t.theme_toggle = lv_switch_create(t.row_theme);
    lv_obj_set_name(t.theme_toggle, "toggle");

    // Siblings sharing a name: LVGL only auto-indexes names ending in '#', so
    // both of these resolve to "toggle" and need an ordinal to tell apart.
    t.toggle_a = lv_switch_create(t.settings_list);
    lv_obj_set_name(t.toggle_a, "toggle");
    t.toggle_b = lv_switch_create(t.settings_list);
    lv_obj_set_name(t.toggle_b, "toggle");

    t.unnamed_box = lv_obj_create(t.settings_list); // deliberately nameless
    t.deep_label = lv_label_create(t.unnamed_box);
    lv_obj_set_name(t.deep_label, "deep_label");
    return t;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ctl path: every path printed reads back to its widget",
                 "[remote][ctl]") {
    PathTree t = build_path_tree(lv_screen_active());

    // Unnamed widgets fall back to an index, same-named siblings get an ordinal in child
    // order, and a name unique among its siblings needs none.
    const std::pair<lv_obj_t*, const char*> printed[] = {
        {t.settings_list, "s/main_content/settings_list"},
        {t.row_theme, "s/main_content/settings_list/row_theme"},
        {t.theme_toggle, "s/main_content/settings_list/row_theme/toggle"},
        {t.toggle_a, "s/main_content/settings_list/toggle[0]"},
        {t.toggle_b, "s/main_content/settings_list/toggle[1]"},
        {t.deep_label, "s/main_content/settings_list/3/deep_label"},
    };
    for (const auto& [widget, path] : printed) {
        CAPTURE(path);
        CHECK(helix::path_of(widget) == path);
        CHECK(helix::resolve_path(path) == widget);
    }
    CHECK(helix::resolve_path(helix::path_of(t.unnamed_box)) == t.unnamed_box);

    // Pure child indices still resolve: a saved script may hold them.
    CHECK(helix::resolve_path("s/0/0/3/0") == t.deep_label);

    // Relative to a `cd` base; an absolute locator ignores the base.
    CHECK(helix::resolve_path("row_theme/toggle", t.settings_list) == t.theme_toggle);
    CHECK(helix::resolve_path("toggle[1]", t.settings_list) == t.toggle_b);
    CHECK(helix::resolve_path("s/main_content/settings_list/row_theme", t.row_theme) ==
          t.row_theme);

    // A new row at the front shifts every child index: the name still holds.
    lv_obj_t* inserted = lv_obj_create(t.settings_list);
    lv_obj_set_name(inserted, "row_new");
    lv_obj_move_to_index(inserted, 0);
    CHECK(helix::resolve_path("s/main_content/settings_list/row_theme") == t.row_theme);
    CHECK(helix::resolve_path("s/0/0/0") == inserted);
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl path: the tail of a path finds a widget deep in the tree",
                 "[remote][ctl]") {
    PathTree t = build_path_tree(lv_screen_active());

    // Names, an ordinal and a child index each match their own segment; none starts at
    // the screen and none is a chain of children from it.
    CHECK(helix::resolve_path("row_theme/toggle") == t.theme_toggle);
    CHECK(helix::resolve_path("settings_list/toggle[1]") == t.toggle_b);
    CHECK(helix::resolve_path("3/deep_label") == t.deep_label);
    CHECK(helix::resolve_path("deep_label") == t.deep_label);

    // The same tail under a base only searches that base's subtree.
    CHECK(helix::resolve_path("row_theme/toggle", t.row_theme) == t.theme_toggle);
    CHECK(helix::resolve_path("row_theme/toggle", t.unnamed_box) == nullptr);

    // A tail nothing carries resolves to nothing.
    CHECK(helix::resolve_path("row_theme/deep_label") == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl path: a tail that fits two widgets reports both",
                 "[remote][ctl]") {
    PathTree t = build_path_tree(lv_screen_active());
    lv_obj_t* other_row = lv_obj_create(t.settings_list);
    lv_obj_set_name(other_row, "row_other");
    lv_obj_t* other_toggle = lv_switch_create(other_row);
    lv_obj_set_name(other_toggle, "toggle");

    std::vector<lv_obj_t*> ambiguous;
    CHECK(helix::resolve_path("toggle", nullptr, &ambiguous) == nullptr);
    REQUIRE(ambiguous.size() == 2);
    CHECK(ambiguous[0] == t.theme_toggle);
    CHECK(ambiguous[1] == other_toggle);

    // One more leading segment tells them apart.
    CHECK(helix::resolve_path("row_other/toggle", nullptr, &ambiguous) == other_toggle);
    CHECK(ambiguous.empty());

    // A hidden twin is not a rival of the widget on screen.
    lv_obj_set_hidden(other_row, true);
    CHECK(helix::resolve_path("toggle") == t.theme_toggle);
}

// --- bounded container-to-control descent (#1179) -----------------------
//
// resolve_actionable() descends a composite row to the control inside it, so
// `click <row>` behaves like tapping the switch. Unbounded, that same descent
// walks a context-menu backdrop's entire subtree and resolves onto whatever
// control the menu contains — dispatching its event and, on a live printer,
// sending G-code from a click whose only intent was to dismiss the menu.

namespace {

void noop_event_cb(lv_event_t*) {}

// The ams_context_menu shape: a full-screen backdrop with a dismiss handler,
// wrapping a card that holds one visible dropdown. The second dropdown row is
// hidden (no toolchanger), which is what leaves exactly one candidate and made
// the descent look unambiguous.
struct ContextMenuTree {
    lv_obj_t* backdrop;
    lv_obj_t* card;
    lv_obj_t* visible_dropdown;
    lv_obj_t* hidden_dropdown;
};

ContextMenuTree build_context_menu(lv_obj_t* parent) {
    ContextMenuTree t{};
    t.backdrop = lv_obj_create(parent);
    lv_obj_set_clickable(t.backdrop, true);
    lv_obj_add_event_cb(t.backdrop, noop_event_cb, LV_EVENT_CLICKED, nullptr);

    t.card = lv_obj_create(t.backdrop);
    lv_obj_set_clickable(t.card, true);

    lv_obj_t* hidden_row = lv_obj_create(t.card);
    lv_obj_set_hidden(hidden_row, true);
    t.hidden_dropdown = lv_dropdown_create(hidden_row);

    lv_obj_t* visible_row = lv_obj_create(t.card);
    t.visible_dropdown = lv_dropdown_create(visible_row);
    return t;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ctl: a backdrop click never resolves into the menu it covers",
                 "[remote][ctl][1179]") {
    ContextMenuTree t = build_context_menu(lv_screen_active());

    lv_obj_t* descended = nullptr;
    std::vector<lv_obj_t*> ambiguous;
    lv_obj_t* resolved = helix::resolve_actionable(t.backdrop, &descended, &ambiguous);

    // The backdrop dismisses; that IS the action. Resolving anywhere else
    // fires an unrelated widget's handler.
    REQUIRE(resolved == t.backdrop);
    REQUIRE(descended == nullptr);
    REQUIRE(resolved != t.visible_dropdown);
    REQUIRE(ambiguous.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl: descent reaches a lone control and never guesses",
                 "[remote][ctl][1179]") {
    // A card below a clickable box, with its own handler: the search must not tunnel
    // through it even though nothing above it claims the click.
    lv_obj_t* outer = lv_obj_create(lv_screen_active());
    lv_obj_set_clickable(outer, true);
    lv_obj_t* card = lv_obj_create(outer);
    lv_obj_add_event_cb(card, noop_event_cb, LV_EVENT_CLICKED, nullptr);
    lv_dropdown_create(card);

    // A settings row that does nothing on its own, its switch inside scaffolding.
    lv_obj_t* row = lv_obj_create(lv_screen_active());
    lv_obj_set_clickable(row, true);
    lv_obj_t* sw = lv_switch_create(lv_obj_create(lv_obj_create(row)));

    // A value control addressed directly: its internals are not a nested target.
    lv_obj_t* dd = lv_dropdown_create(lv_screen_active());

    lv_obj_t* box = lv_obj_create(lv_screen_active());
    lv_obj_t* a = lv_switch_create(box);
    lv_obj_t* b = lv_slider_create(box);

    struct Row {
        const char* name;
        lv_obj_t* target;
        lv_obj_t* resolved;
        lv_obj_t* descended;
        std::vector<lv_obj_t*> ambiguous;
    };
    const Row rows[] = {
        {"nested click target", outer, outer, nullptr, {}},
        {"composite row", row, sw, sw, {}},
        {"value control", dd, dd, nullptr, {}},
        {"two candidates", box, box, nullptr, {a, b}},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        lv_obj_t* descended = nullptr;
        std::vector<lv_obj_t*> ambiguous;
        CHECK(helix::resolve_actionable(r.target, &descended, &ambiguous) == r.resolved);
        CHECK(descended == r.descended);
        CHECK(ambiguous == r.ambiguous);
    }
}

// --- over the socket ----------------------------------------------------

namespace {

/// A live RemoteControlServer on a private socket, and a client connection to it.
struct CtlClickRig {
    std::string sock = (std::filesystem::temp_directory_path() /
                        ("helix_ctl_click_" + std::to_string(::getpid()) + ".sock"))
                           .string();
    helix::RemoteControlServer server;
    int fd = -1;
    int next_id = 1;

    CtlClickRig() {
        ::unlink(sock.c_str());
        helix::RemoteConfig config;
        config.socket_path = sock;
        REQUIRE(server.start(config));

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        REQUIRE(sock.size() < sizeof(addr.sun_path));
        std::strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        REQUIRE(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    }

    ~CtlClickRig() {
        if (fd >= 0) {
            ::close(fd);
        }
        server.stop();
        ::unlink(sock.c_str());
    }

    CtlClickRig(const CtlClickRig&) = delete;
    CtlClickRig& operator=(const CtlClickRig&) = delete;

    /// `click <name>`.
    nlohmann::json click(const std::string& name) {
        return call("click", "name", name);
    }

    /// One request with one string parameter.
    nlohmann::json call(const std::string& method, const std::string& key,
                        const std::string& value) {
        const nlohmann::json reply = request(method, {{key, value}});
        REQUIRE(reply.contains("result"));
        return reply["result"];
    }

    /// The whole JSON-RPC reply, result or error, to one request. The transport
    /// thread services it through the UI queue, so this thread must drain while
    /// waiting for the reply.
    nlohmann::json request(const std::string& method, const nlohmann::json& params) {
        const nlohmann::json req = {
            {"jsonrpc", "2.0"}, {"method", method}, {"params", params}, {"id", next_id++}};
        const std::string line = req.dump() + "\n";
        REQUIRE(send(fd, line.data(), line.size(), 0) == static_cast<ssize_t>(line.size()));

        std::string response;
        char buf[4096];
        for (int i = 0; i < 50 && response.find('\n') == std::string::npos; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            struct pollfd pfd {
                fd, POLLIN, 0
            };
            if (poll(&pfd, 1, 200) <= 0) {
                continue;
            }
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            response.append(buf, static_cast<size_t>(n));
        }
        REQUIRE(response.find('\n') != std::string::npos);
        response.erase(response.find('\n'));
        const nlohmann::json reply = nlohmann::json::parse(response, nullptr, false);
        REQUIRE(!reply.is_discarded());
        return reply;
    }
};

/// Appends the event code it receives to the std::vector<int> in its user data.
void record_code_cb(lv_event_t* e) {
    static_cast<std::vector<int>*>(lv_event_get_user_data(e))
        ->push_back(static_cast<int>(lv_event_get_code(e)));
}

} // namespace

// `ls @s` can scope to a screen that carries no name of its own (a demo screen):
// lv_obj_get_name_resolved() reads the NULL name of an unnamed parentless object.
TEST_CASE_METHOD(LVGLTestFixture, "ctl ls: an unnamed active screen scopes without crashing",
                 "[remote][ctl]") {
    lv_obj_t* previous = lv_screen_active();
    lv_obj_t* screen = lv_obj_create(NULL);
    lv_obj_set_name(lv_obj_create(screen), "probe");
    lv_obj_create(screen); // index 1, deliberately nameless
    lv_screen_load(screen);

    {
        CtlClickRig rig;
        const nlohmann::json result = rig.call("describe_screen", "path", "s");
        CHECK(result.value("scope", "") == "s");
        REQUIRE(result.contains("widgets"));
        REQUIRE(result["widgets"].size() == 2); // the scope root, then its named child
        CHECK(result["widgets"][0].value("name", "") == "");
        CHECK(result["widgets"][1].value("path", "") == "s/probe");

        // The nameless child stays addressable by LVGL's crafted "<class>_<index>" name.
        const std::string crafted = rig.call("resolve", "path", "s/1").value("name", "");
        CHECK(crafted.rfind("lv_obj_", 0) == 0);
    }

    lv_screen_load(previous);
    lv_obj_delete(screen);
}

// A click delivers what a quick tap does, in order. A checkable button acts on CLICKED
// (extruder selector), so flipping CHECKED alone would leave it dead.
// [slow]: real waits in the ctl round trip.
TEST_CASE_METHOD(LVGLTestFixture, "ctl click: delivers a quick tap and says when nothing hears it",
                 "[remote][ctl][tap_hold][slow]") {
    auto button = [](lv_obj_t* parent, const char* name) {
        lv_obj_t* btn = lv_button_create(parent);
        lv_obj_set_name(btn, name);
        return btn;
    };
    auto listen = [](lv_obj_t* obj, std::vector<int>& codes) {
        lv_obj_add_event_cb(obj, record_code_cb, LV_EVENT_SHORT_CLICKED, &codes);
        lv_obj_add_event_cb(obj, record_code_cb, LV_EVENT_CLICKED, &codes);
    };
    const std::vector<int> tap{LV_EVENT_SHORT_CLICKED, LV_EVENT_CLICKED};
    CtlClickRig rig;

    std::vector<int> plain;
    listen(button(lv_screen_active(), "ctl_tap_button"), plain);
    const nlohmann::json r = rig.click("ctl_tap_button");
    CHECK(plain == tap);
    CHECK(r.value("tap_handled", false));
    CHECK_FALSE(r.contains("warning"));

    std::vector<int> checked;
    lv_obj_t* checkable = button(lv_screen_active(), "ctl_checkable_button");
    lv_obj_set_checkable(checkable, true);
    listen(checkable, checked);
    CHECK(rig.click("ctl_checkable_button").value("toggled_to", -1) == 1);
    CHECK(lv_obj_has_state(checkable, LV_STATE_CHECKED));
    CHECK(checked == tap);
    CHECK(rig.click("ctl_checkable_button").value("toggled_to", -1) == 0);
    CHECK_FALSE(lv_obj_has_state(checkable, LV_STATE_CHECKED));
    CHECK(checked.size() == 4);

    std::vector<int> held;
    lv_obj_add_event_cb(button(lv_screen_active(), "ctl_hold_only"), record_code_cb,
                        LV_EVENT_LONG_PRESSED, &held);
    const nlohmann::json hold = rig.click("ctl_hold_only");
    CHECK(hold.value("handlers", 0) == 1);
    CHECK_FALSE(hold.value("tap_handled", true));
    CHECK(hold.value("warning", std::string()).find("long_press") != std::string::npos);
    CHECK(held.empty());

    // A tap handled by a bubbled-to parent counts; without EVENT_BUBBLE it hears nothing.
    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    std::vector<int> bubbled;
    lv_obj_add_event_cb(parent, record_code_cb, LV_EVENT_SHORT_CLICKED, &bubbled);
    lv_obj_t* child = button(parent, "ctl_bubbling_child");
    lv_obj_set_event_bubble(child, true);
    const nlohmann::json up = rig.click("ctl_bubbling_child");
    CHECK(up.value("tap_handled", false));
    CHECK_FALSE(up.contains("warning"));
    CHECK(bubbled == std::vector<int>{LV_EVENT_SHORT_CLICKED});
    lv_obj_set_event_bubble(child, false);
    CHECK_FALSE(rig.click("ctl_bubbling_child").value("tap_handled", true));
}

// A dimmed, sleeping or screensaver display hides the active screen (the hide
// hold), so every widget on it has a hidden ancestor until the display wakes.
// ctl drives the UI as a user who has already woken it.
TEST_CASE_METHOD(LVGLTestFixture, "ctl click: a sleeping display is woken before the tap is judged",
                 "[remote][ctl]") {
    lv_obj_t* btn = lv_button_create(lv_screen_active());
    lv_obj_set_name(btn, "ctl_asleep_button");
    std::vector<int> codes;
    lv_obj_add_event_cb(btn, record_code_cb, LV_EVENT_CLICKED, &codes);

    // A real wake inside an update batch unhides the screen only on a later
    // pass of the main loop, so the stand-in defers its release the same way.
    struct SleepingDisplay {
        std::function<void()> previous = helix::display_wake_handler();
        int wakes = 0;
        SleepingDisplay() {
            helix::active_screen_hide_hold().acquire(lv_screen_active());
            helix::set_display_wake_handler([this] {
                ++wakes;
                helix::ui::queue_update("test sleeping display wake", [] {
                    if (helix::active_screen_hide_hold().is_held()) {
                        helix::active_screen_hide_hold().release();
                    }
                });
            });
        }
        ~SleepingDisplay() {
            helix::set_display_wake_handler(previous);
            if (helix::active_screen_hide_hold().is_held()) {
                helix::active_screen_hide_hold().release();
            }
        }
        SleepingDisplay(const SleepingDisplay&) = delete;
        SleepingDisplay& operator=(const SleepingDisplay&) = delete;
    } display;
    REQUIRE(lv_obj_is_hidden(lv_screen_active()));

    CtlClickRig rig;
    const nlohmann::json reply = rig.request("click", {{"name", "ctl_asleep_button"}});
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(reply.contains("error"));
    CHECK(display.wakes > 0);
    CHECK(codes == std::vector<int>{LV_EVENT_CLICKED});
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ctl navigate: a widget name gets a quick tap, past a hidden twin",
                 "[remote][ctl][tap_hold]") {
    lv_obj_t* hidden_host = lv_obj_create(lv_screen_active());
    lv_obj_set_hidden(hidden_host, true);
    lv_obj_t* twin = lv_button_create(hidden_host);
    lv_obj_set_name(twin, "ctl_twin_button");
    lv_obj_t* shown = lv_button_create(lv_obj_create(lv_screen_active()));
    lv_obj_set_name(shown, "ctl_twin_button");
    std::vector<int> twin_codes;
    std::vector<int> shown_codes;
    lv_obj_add_event_cb(twin, record_code_cb, LV_EVENT_CLICKED, &twin_codes);
    lv_obj_add_event_cb(shown, record_code_cb, LV_EVENT_SHORT_CLICKED, &shown_codes);
    lv_obj_add_event_cb(shown, record_code_cb, LV_EVENT_CLICKED, &shown_codes);

    CtlClickRig rig;
    const nlohmann::json r = rig.call("navigate", "panel", "ctl_twin_button");
    CHECK(r.value("kind", std::string()) == "widget");
    CHECK(twin_codes.empty());
    CHECK(shown_codes == std::vector<int>{LV_EVENT_SHORT_CLICKED, LV_EVENT_CLICKED});
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl click: two visible widgets of one name are both reported",
                 "[remote][ctl]") {
    lv_obj_t* first = lv_button_create(lv_screen_active());
    lv_obj_set_name(first, "ctl_shared_name");
    lv_obj_t* second = lv_button_create(lv_screen_active());
    lv_obj_set_name(second, "ctl_shared_name");
    lv_obj_t* hidden_host = lv_obj_create(lv_screen_active());
    lv_obj_set_hidden(hidden_host, true);
    lv_obj_set_name(lv_button_create(hidden_host), "ctl_shared_name");

    CtlClickRig rig;
    const nlohmann::json r = rig.click("ctl_shared_name");
    CHECK(r.value("path", std::string()) == helix::path_of(second));
    REQUIRE(r.contains("name_matches"));
    CHECK(r["name_matches"] ==
          nlohmann::json::array({helix::path_of(first), helix::path_of(second)}));

    lv_obj_delete(second);
    const nlohmann::json single = rig.click("ctl_shared_name");
    CHECK_FALSE(single.contains("name_matches"));
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl geom: names the widget it measured and what hides it",
                 "[remote][ctl]") {
    lv_obj_t* host = lv_obj_create(lv_screen_active());
    lv_obj_set_name(host, "ctl_geom_host");
    lv_obj_t* inner = lv_obj_create(host);
    lv_obj_set_name(inner, "ctl_geom_inner");

    CtlClickRig rig;
    const nlohmann::json shown = rig.call("geom", "name", "ctl_geom_inner");
    CHECK(shown.value("resolved_path", std::string()) == helix::path_of(inner));
    CHECK_FALSE(shown.contains("hidden_by"));

    lv_obj_set_hidden(host, true);
    const nlohmann::json hidden = rig.call("geom", "path", helix::path_of(inner));
    CHECK(hidden["widgets"][0].value("hidden", true) == false);
    CHECK(hidden.value("hidden_by", std::string()) == helix::path_of(host));
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl click: a widget its tap deletes gets nothing more",
                 "[remote][ctl][tap_hold]") {
    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    std::vector<int> parent_codes;
    lv_obj_add_event_cb(parent, record_code_cb, LV_EVENT_CLICKED, &parent_codes);
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_name(btn, "ctl_self_deleting");
    lv_obj_set_event_bubble(btn, true);
    lv_obj_add_event_cb(
        btn, [](lv_event_t* e) { lv_obj_delete(lv_event_get_current_target_obj(e)); },
        LV_EVENT_SHORT_CLICKED, nullptr);

    CtlClickRig rig;
    rig.click("ctl_self_deleting");
    CHECK(lv_obj_get_child_count(parent) == 0);
    CHECK(parent_codes.empty());
}

// --- ctl overflow ------------------------------------------------------------

TEST_CASE_METHOD(LVGLTestFixture,
                 "ctl overflow: reports content past the box, not content inside it",
                 "[remote][ctl]") {
    auto box = [&](lv_obj_t* parent, const char* name, int32_t w, int32_t h) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_set_name(o, name);
        lv_obj_set_size(o, w, h);
        lv_obj_set_style_pad_all(o, 0, 0);
        lv_obj_set_style_border_width(o, 0, 0);
        return o;
    };
    lv_obj_t* root = box(test_screen(), "root", 400, 400);
    lv_obj_t* tight = box(root, "tight", 100, 100);
    box(tight, "wide_child", 104, 50);
    lv_obj_t* roomy = box(root, "roomy", 100, 100);
    box(roomy, "small_child", 90, 90);
    lv_obj_t* hidden = box(root, "hidden", 100, 100);
    box(hidden, "hidden_child", 150, 150);
    lv_obj_set_hidden(hidden, true);
    lv_obj_t* dotted = lv_label_create(box(root, "dotted_host", 100, 30));
    lv_obj_set_size(dotted, 40, 20);
    lv_label_set_long_mode(dotted, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_text(dotted, "a label far too long to fit in forty pixels");
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_update_layout(root);

    const auto found = helix::find_overflow(root);
    REQUIRE(found.size() == 1);
    CHECK(found[0].obj == tight);
    CHECK(found[0].right == 4);
    CHECK(found[0].bottom == 0);
}

// --- ctl scroll --------------------------------------------------------------

namespace {

// An overlay shape: a scrolling viewport holding a plain, non-scrolling column
// that is taller than the viewport, with the target row at its far end.
struct ScrollTree {
    lv_obj_t* viewport;
    lv_obj_t* column;
    lv_obj_t* row;
};

ScrollTree build_scroll_tree(lv_obj_t* screen) {
    auto box = [](lv_obj_t* parent, int32_t w, int32_t h) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_set_size(o, w, h);
        lv_obj_set_style_pad_all(o, 0, 0);
        lv_obj_set_style_border_width(o, 0, 0);
        return o;
    };
    ScrollTree t{};
    t.viewport = box(screen, 200, 200);
    t.column = box(t.viewport, 200, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(t.column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(t.column, 0, 0);
    for (int i = 0; i < 9; ++i) {
        box(t.column, 200, 100);
    }
    t.row = box(t.column, 200, 100);
    lv_obj_update_layout(screen);
    return t;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ctl scroll: a row below the fold ends up inside the viewport",
                 "[remote][ctl][scroll]") {
    ScrollTree t = build_scroll_tree(test_screen());
    REQUIRE(helix::view_clipper(t.row) == t.viewport);

    CHECK(helix::scroll_into_view(t.row) == nullptr);

    lv_area_t row, view;
    lv_obj_get_coords(t.row, &row);
    lv_obj_get_coords(t.viewport, &view);
    CHECK(row.y1 >= view.y1);
    CHECK(row.y2 <= view.y2);
    CHECK(lv_obj_get_scroll_y(t.viewport) == 800);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ctl scroll: a widget taller than the viewport only has to overlap it",
                 "[remote][ctl][scroll]") {
    ScrollTree t = build_scroll_tree(test_screen());
    lv_obj_set_height(t.row, 300);
    lv_obj_update_layout(test_screen());

    CHECK(helix::scroll_into_view(t.row) == nullptr);
}

namespace {

/// The error message `scroll` answers for @p obj, empty when it succeeds.
std::string scroll_error(CtlClickRig& rig, lv_obj_t* obj) {
    const nlohmann::json reply = rig.request("scroll", {{"path", helix::path_of(obj)}});
    if (!reply.contains("error")) {
        return {};
    }
    return reply["error"].value("message", std::string());
}

void load_screen_cb(lv_event_t* e) {
    lv_screen_load(static_cast<lv_obj_t*>(lv_event_get_user_data(e)));
}

} // namespace

// The reply names which kind of ancestor keeps the widget out of view, so the
// caller knows whether to unhide something, change screens or scroll it.
// [slow]: real waits in the ctl round trip.
TEST_CASE_METHOD(LVGLTestFixture, "ctl scroll: the reply says why a widget stays out of view",
                 "[remote][ctl][scroll][slow]") {
    using Catch::Matchers::ContainsSubstring;
    ScrollTree t = build_scroll_tree(lv_screen_active());
    CtlClickRig rig;

    lv_obj_set_hidden(t.column, true);
    CHECK_THAT(scroll_error(rig, t.row),
               ContainsSubstring("hidden by " + helix::path_of(t.column)));
    lv_obj_set_hidden(t.column, false);

    lv_obj_set_scrollable(t.viewport, false);
    CHECK_THAT(scroll_error(rig, t.row),
               ContainsSubstring("clipped by " + helix::path_of(t.viewport)));
    lv_obj_set_scrollable(t.viewport, true);

    // Scrolling the viewport loads another screen, so the row's own screen is no
    // longer on the display once it has been scrolled into view.
    lv_obj_t* const home = lv_screen_active();
    lv_obj_t* other = lv_obj_create(nullptr);
    lv_obj_add_event_cb(t.viewport, load_screen_cb, LV_EVENT_SCROLL, other);
    const std::string error = scroll_error(rig, t.row);
    lv_screen_load(home);
    lv_obj_delete(other);
    CHECK_THAT(error, ContainsSubstring("on inactive screen"));
}

// [slow]: real waits in the ctl round trip.
TEST_CASE_METHOD(LVGLTestFixture,
                 "ctl wait_for takes its observer off the subject when it times out",
                 "[remote][ctl][slow]") {
    static helix::Subject probe;
    probe.init_int(0);
    lv_xml_register_subject(nullptr, "ctl_wait_for_probe", &probe);
    CtlClickRig rig;

    const nlohmann::json reply =
        rig.request("wait_for", {{"name", "ctl_wait_for_probe"}, {"value", 1}, {"timeout", 1}});
    CHECK(reply.contains("error"));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_ll_get_len(&(&probe)->subs_ll) == 0);
    probe.reset();
}

namespace {

lv_obj_t* plain_box(lv_obj_t* parent, int32_t x, int32_t y, int32_t w, int32_t h) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, w, h);
    return box;
}

lv_obj_t* label_at(lv_obj_t* parent, const char* text, int32_t x, int32_t y) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    return label;
}

std::vector<std::string> label_texts(const nlohmann::json& result) {
    std::vector<std::string> texts;
    for (const auto& entry : result["labels"]) {
        texts.push_back(entry["text"].get<std::string>());
    }
    return texts;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ctl text: no target lists the visible labels in reading order",
                 "[remote][ctl][text]") {
    CtlClickRig rig;
    lv_obj_t* root = plain_box(lv_screen_active(), 0, 0, 400, 300);
    label_at(root, "bottom", 10, 200);
    label_at(root, "right", 200, 40);
    label_at(root, "left", 10, 43);
    label_at(root, "top", 10, 0);
    label_at(root, "", 10, 120); // nothing to read
    // A tall label heads its row; a line whose middle sits below it starts the next.
    lv_obj_set_height(label_at(root, "tall", 300, 100), 60);
    label_at(root, "beside", 10, 105);
    label_at(root, "under", 10, 155);

    lv_obj_t* hidden_row = plain_box(root, 0, 80, 100, 20);
    lv_obj_set_hidden(hidden_row, true);
    label_at(hidden_row, "hidden", 0, 0);

    lv_obj_t* viewport = plain_box(root, 0, 250, 100, 20);
    label_at(viewport, "scrolled out", 0, 60);

    lv_obj_t* modal = plain_box(lv_layer_top(), 0, 0, 400, 300);
    label_at(modal, "in modal", 300, 280);

    const nlohmann::json reply = rig.request("text", nlohmann::json::object());
    lv_obj_delete(modal);
    REQUIRE(reply.contains("result"));
    const nlohmann::json& result = reply["result"];
    CHECK(label_texts(result) == std::vector<std::string>{"top", "left", "right", "beside", "tall",
                                                          "under", "bottom", "in modal"});
    CHECK(result["count"] == 8);
    CHECK(result["lines"].size() == 8);
    const nlohmann::json& first = result["labels"][0];
    CHECK(first["y"] == 0);
    CHECK(first["x"] == 10);
    CHECK(first["path"].get<std::string>().rfind("s/", 0) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ctl back: a modal closes before any overlay and says it was dismissed",
                 "[remote][ctl][back]") {
    CtlClickRig rig;
    int dismissed = 0;
    auto open_modal = [&] {
        helix::ui::ConfirmOptions opts;
        opts.on_dismiss = [&dismissed] { ++dismissed; };
        lv_obj_t* dialog =
            helix::ui::modal_confirm("Clear", "Sure?", ModalSeverity::Info, "OK", [] {}, opts);
        REQUIRE(dialog != nullptr);
    };

    label_at(lv_screen_active(), "behind", 0, 0);
    open_modal();
    // The dialog's backdrop covers the screen: `text` reads the dialog alone.
    const nlohmann::json shown = rig.request("text", nlohmann::json::object())["result"];
    CHECK(shown.contains("dialog"));
    const std::vector<std::string> texts = label_texts(shown);
    CHECK(std::find(texts.begin(), texts.end(), "Sure?") != texts.end());
    CHECK(std::find(texts.begin(), texts.end(), "behind") == texts.end());

    nlohmann::json reply = rig.request("go_back", nlohmann::json::object());
    REQUIRE(reply.contains("result"));
    CHECK(reply["result"]["closed"] == "modal");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(dismissed == 1);
    CHECK(ModalStack::instance().top_dialog() == nullptr);

    // With nothing open Back falls through to the overlay stack.
    reply = rig.request("go_back", nlohmann::json::object());
    REQUIRE(reply.contains("result"));
    CHECK(reply["result"]["closed"] != "modal");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(dismissed == 1);

    // `key back` takes the same path whichever widget holds the focus.
    open_modal();
    reply = rig.request("key", {{"keys", {"back"}}});
    REQUIRE(reply.contains("result"));
    REQUIRE(reply["result"].contains("closed"));
    CHECK(reply["result"]["closed"][0].get<std::string>().rfind("modal:", 0) == 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(dismissed == 2);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
}
