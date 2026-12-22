// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_action_prompt.cpp
 * @brief Unit tests for ActionPromptManager - Klipper's action:prompt protocol
 *
 * Tests the parsing of action:prompt messages from Klipper's notify_gcode_response.
 *
 * Protocol specification (from Klipper docs):
 * - Messages arrive via `notify_gcode_response` with "// action:" prefix
 * - Commands: prompt_begin, prompt_text, prompt_button, prompt_footer_button,
 *   prompt_button_group_start/end, prompt_show, prompt_end, notify
 */

#include "../lvgl_test_fixture.h"
#include "action_prompt_manager.h"
#include "color_utils.h"
#include "core/update_queue.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("parse_action_line: commands, payloads and refused lines", "[action_prompt][parser]") {
    struct Row {
        const char* line;
        const char* command; ///< nullptr = refused
        const char* payload;
    };
    const Row rows[] = {
        {"// action:prompt_begin Title", "prompt_begin", "Title"},
        {"  // action:prompt_begin Title", "prompt_begin", "Title"},
        {"// action:prompt_text   Multiple  spaces  ", "prompt_text", "  Multiple  spaces  "},
        {"// action:prompt_text Tab\there", "prompt_text", "Tab\there"},
        {"// action:prompt_show", "prompt_show", ""},
        {"// action:notify Print complete!", "notify", "Print complete!"},
        {"// action:frobnicate arg", "frobnicate", "arg"},
        // FlashForge/ZMOD sends its runout abort with no space after the command.
        {"// action:prompt_beginResumption interrupted!!!", "prompt_begin",
         "Resumption interrupted!!!"},
        {"// action:prompt_textOnly", "prompt_text", "Only"},
        // The longest command wins: prompt_button must not eat the group commands.
        {"// action:prompt_button_group_startX", "prompt_button_group_start", "X"},
        {"// action:prompt_button_group_start", "prompt_button_group_start", ""},
        // A snake_case extension may be a newer protocol command: not split.
        {"// action:prompt_begin_v2 Title", "prompt_begin_v2", "Title"},
        {"", nullptr, ""},
        {"//", nullptr, ""},
        {"G1 X10 Y20 E1.5", nullptr, ""},
        {"; This is a comment", nullptr, ""},
        {"// some other comment", nullptr, ""},
        {"// action", nullptr, ""},
        {"// actionprompt_begin Title", nullptr, ""},
        {"//action:prompt_begin Title", nullptr, ""},
        {"// ACTION:prompt_begin Title", nullptr, ""},
        {"// Action:prompt_begin Title", nullptr, ""},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const auto result = ActionPromptManager::parse_action_line(row.line);
        REQUIRE(result.has_value() == (row.command != nullptr));
        if (result) {
            CHECK(result->command == row.command);
            CHECK(result->payload == row.payload);
        }
    }
}

// Fluidd, Mainsail, GuppyScreen and Z-Mod take a button color as hex in the
// third field; the fourth field is the deprecated spelling of the same thing
// (#1806).
TEST_CASE("parse_button_spec: label, gcode, style and fill", "[action_prompt][button][1806]") {
    struct Row {
        const char* spec;
        const char* label;
        const char* gcode;
        const char* style;
        std::optional<uint32_t> fill;
    };
    const Row rows[] = {
        {"", "", "", "", {}},
        {"|||", "", "", "", {}},
        {"||info", "", "", "info", {}},
        {"OK", "OK", "OK", "", {}},
        {"Preheat|M104 S200", "Preheat", "M104 S200", "", {}},
        {"OK|CONFIRM|primary", "OK", "CONFIRM", "primary", {}},
        {"ABORT||error", "ABORT", "ABORT", "error", {}},
        {"OK|CONFIRM|invalid_color", "OK", "CONFIRM", "invalid_color", {}},
        {"A|B button|GCODE", "A", "B button", "GCODE", {}},
        {" Label | GCODE | primary ", " Label ", " GCODE ", " primary ", {}},
        {"OK|CONFIRM|primary|7c4b00|extra", "OK", "CONFIRM", "primary", 0x7c4b00},
        {"Label|GCODE||ff0000", "Label", "GCODE", "", 0xff0000},
        {"Label|GCODE|primary|", "Label", "GCODE", "primary", {}},
        {"Label|GCODE|warning|zzzzzz", "Label", "GCODE", "warning", {}},
        // A swatch tile's placeholder label goes only when a fill replaces it.
        {"_ |SLOT=1|primary|ffffff", "", "SLOT=1", "primary", 0xffffff},
        {"_|SLOT=1 HEX=0acc38|primary|0acc38", "", "SLOT=1 HEX=0acc38", "primary", 0x0acc38},
        {"_ |SLOT=1 HIDE=0|21cc3d", "", "SLOT=1 HIDE=0", "", 0x21cc3d},
        {"_|GCODE|primary", "_", "GCODE", "primary", {}},
        {"Dark|GCODE|ff5722", "Dark", "GCODE", "", 0xff5722},
        {"Light|GCODE|#e0e0e0", "Light", "GCODE", "", 0xe0e0e0},
        {"Red|GCODE|#f00", "Red", "GCODE", "", 0xff0000},
        {"A|G|#ff5722cc", "A", "G", "", 0xff5722},
        {"A|G|0xff5722", "A", "G", "", 0xff5722},
        {"A|G| ff5722 ", "A", "G", "", 0xff5722},
        {"L|G|ff0000|00ff00", "L", "G", "", 0x00ff00},
        {"L|G|ff0000|nope", "L", "G", "", 0xff0000},
    };
    for (const Row& row : rows) {
        INFO("spec: '" << row.spec << "'");
        const auto button = ActionPromptManager::parse_button_spec(row.spec);
        CHECK(button.label == row.label);
        CHECK(button.gcode == row.gcode);
        CHECK(button.color == row.style);
        CHECK(button.hex_color.empty() == !row.fill.has_value());
        if (row.fill) {
            CHECK(parse_hex_color(button.hex_color) == row.fill);
        }
    }
}

TEST_CASE("ActionPromptManager: a whole prompt from begin to end", "[action_prompt][build]") {
    ActionPromptManager manager;
    int shows = 0;
    int closes = 0;
    std::string notified;
    manager.set_on_show([&shows](const PromptData&) { shows++; });
    manager.set_on_close([&closes]() { closes++; });
    manager.set_on_notify([&notified](const std::string& msg) { notified = msg; });
    auto send = [&manager](const std::string& action) {
        manager.process_line("// action:" + action);
    };

    const std::string long_text(1000, 'x');
    send("prompt_begin MMU Selector");
    send("prompt_text Pipe | and \\n stay, \xC2\xA9 too");
    manager.process_line("G1 X10 Y20");
    manager.process_line("");
    send("prompt_text " + long_text);
    send("prompt_button_group_end"); // no group open
    send("prompt_button Before");
    send("prompt_button_group_start");
    send("prompt_button Slot 1|T0|primary");
    send("prompt_button Slot 2|T1|info");
    send("prompt_button_group_end");
    send("prompt_button_group_start");
    send("prompt_button_group_end"); // empty group
    send("prompt_button_group_start");
    send("prompt_button Slot 3|T2");
    send("prompt_button_group_end");
    send("prompt_footer_button Cancel|CANCEL|secondary");
    send("notify Standalone notification");
    CHECK(notified == "Standalone notification");
    CHECK(shows == 0);
    send("prompt_show");
    REQUIRE(manager.has_active_prompt());
    CHECK(shows == 1);

    const PromptData* prompt = manager.get_current_prompt();
    REQUIRE(prompt != nullptr);
    CHECK(prompt->title == "MMU Selector");
    CHECK(prompt->text_lines ==
          std::vector<std::string>{"Pipe | and \\n stay, \xC2\xA9 too", long_text});
    REQUIRE(prompt->buttons.size() == 5);
    const auto& b = prompt->buttons;
    CHECK(b[0].label == "Before");
    CHECK(b[0].group_id == -1);
    CHECK(b[1].group_id >= 0);
    CHECK(b[2].group_id == b[1].group_id);
    CHECK(b[2].gcode == "T1");
    CHECK(b[3].group_id >= 0);
    CHECK(b[3].group_id != b[1].group_id);
    CHECK(b[4].label == "Cancel");
    CHECK(b[4].group_id == -1);
    for (int i = 0; i < 5; i++) {
        CAPTURE(i);
        CHECK(b[i].is_footer == (i == 4));
    }

    CHECK(closes == 0);
    send("prompt_end");
    CHECK(closes == 1);
    CHECK_FALSE(manager.has_active_prompt());
    CHECK(manager.get_current_prompt() == nullptr);

    // A group left open at show time keeps its buttons grouped, and a new prompt
    // over a showing one closes the old one first.
    send("prompt_begin Unclosed");
    send("prompt_button_group_start");
    send("prompt_button In group");
    send("prompt_show");
    REQUIRE(manager.get_current_prompt() != nullptr);
    CHECK(manager.get_current_prompt()->buttons[0].group_id >= 0);
    send("prompt_begin Next");
    CHECK(closes == 2);
    send("prompt_show");
    CHECK(shows == 3);
}

TEST_CASE("ActionPromptManager: state after lines in and out of order", "[action_prompt][state]") {
    using State = ActionPromptManager::State;
    struct Row {
        const char* name;
        std::vector<const char*> actions;
        State state;
        const char* title; ///< of the prompt on screen
    };
    const Row rows[] = {
        {"text with no begin", {"prompt_text Orphan"}, State::IDLE, nullptr},
        {"button with no begin", {"prompt_button Orphan"}, State::IDLE, nullptr},
        {"show with no begin", {"prompt_show"}, State::IDLE, nullptr},
        {"end with nothing open", {"prompt_end"}, State::IDLE, nullptr},
        {"notify alone", {"notify Hello"}, State::IDLE, nullptr},
        {"begin", {"prompt_begin A"}, State::BUILDING, nullptr},
        {"end while building", {"prompt_begin A", "prompt_end"}, State::IDLE, nullptr},
        {"empty title", {"prompt_begin ", "prompt_show"}, State::SHOWING, ""},
        {"begin twice", {"prompt_begin A", "prompt_begin B", "prompt_show"}, State::SHOWING, "B"},
        {"begin over a shown prompt",
         {"prompt_begin A", "prompt_show", "prompt_begin B"},
         State::BUILDING,
         nullptr},
        {"notify over a shown prompt",
         {"prompt_begin A", "prompt_show", "notify Hi"},
         State::SHOWING,
         "A"},
        {"a whole cycle",
         {"prompt_begin A", "prompt_show", "notify Hi", "prompt_end"},
         State::IDLE,
         nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ActionPromptManager manager; // no callbacks set
        for (const char* action : row.actions) {
            manager.process_line(std::string("// action:") + action);
        }
        CHECK(manager.get_state() == row.state);
        CHECK(manager.has_active_prompt() == (row.state == State::SHOWING));
        REQUIRE((manager.get_current_prompt() != nullptr) == (row.title != nullptr));
        if (row.title) {
            CHECK(manager.get_current_prompt()->title == row.title);
        }
    }
}

// A reader on the WebSocket thread can call the accessors while the main thread
// tears the manager down, so they must never reach into it.
TEST_CASE("ActionPromptManager: the static accessors follow the registered manager",
          "[action_prompt][static]") {
    auto check_idle = []() {
        CHECK_FALSE(ActionPromptManager::is_showing());
        CHECK(ActionPromptManager::current_prompt_name().empty());
    };
    ActionPromptManager::set_instance(nullptr);
    check_idle();

    auto manager = std::make_unique<ActionPromptManager>();
    manager->process_line("// action:prompt_begin AFC Lane Error");
    manager->process_line("// action:prompt_show");
    check_idle(); // not registered yet
    ActionPromptManager::set_instance(manager.get());
    CHECK(ActionPromptManager::is_showing());
    CHECK(ActionPromptManager::current_prompt_name() == "AFC Lane Error");

    manager->process_line("// action:prompt_end");
    check_idle();
    manager->process_line("// action:prompt_begin AFC Error");
    check_idle(); // still building
    manager->process_line("// action:prompt_show");
    CHECK(ActionPromptManager::current_prompt_name() == "AFC Error");

    manager.reset();
    check_idle();
    ActionPromptManager::set_instance(nullptr);
}

// Closing on screen (closed_on_screen)

namespace {
/// A manager whose prompt "AFC Lane Error" is SHOWING, registered as the instance.
struct ShowingPrompt {
    ActionPromptManager manager;
    int close_count = 0;
    int show_count = 0;
    ShowingPrompt() {
        ActionPromptManager::set_instance(&manager);
        manager.set_on_close([this]() { close_count++; });
        manager.set_on_show([this](const PromptData&) { show_count++; });
        manager.process_line("// action:prompt_begin AFC Lane Error");
        manager.process_line("// action:prompt_show");
    }
    ~ShowingPrompt() {
        ActionPromptManager::set_instance(nullptr);
    }
    bool ended() const {
        return manager.get_state() == ActionPromptManager::State::IDLE &&
               !ActionPromptManager::is_showing() &&
               ActionPromptManager::current_prompt_name().empty();
    }
};
} // namespace

TEST_CASE("ActionPromptManager: closed_on_screen per close kind", "[action_prompt][state]") {
    ShowingPrompt p;
    REQUIRE(ActionPromptManager::is_showing());

    SECTION("a button that sent its gcode ends locally and sends nothing more") {
        CHECK_FALSE(p.manager.closed_on_screen(PromptCloseKind::ButtonWithGcode));
        CHECK(p.ended());
    }
    SECTION("a button without a gcode ends and asks for prompt_end") {
        CHECK(p.manager.closed_on_screen(PromptCloseKind::ButtonWithoutGcode));
        CHECK(p.ended());
    }
    SECTION("a backdrop tap or ESC ends and asks for prompt_end") {
        CHECK(p.manager.closed_on_screen(PromptCloseKind::UserDismiss));
        CHECK(p.ended());
    }
    SECTION("an external sweep ends locally and sends nothing") {
        CHECK_FALSE(p.manager.closed_on_screen(PromptCloseKind::External));
        CHECK(p.ended());
    }

    // The dialog is already closing; firing on_close would hide it a second time.
    CHECK(p.close_count == 0);
    // The prompt_end Klipper echoes back is then a no-op.
    p.manager.process_line("// action:prompt_end");
    CHECK(p.close_count == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ActionPromptManager: hot reload keeps the prompt and re-shows it",
                 "[action_prompt][state]") {
    ShowingPrompt p;
    REQUIRE(p.show_count == 1);

    SECTION("re-shown on the next drain, nothing sent") {
        CHECK_FALSE(p.manager.closed_on_screen(PromptCloseKind::HotReload));
        CHECK(ActionPromptManager::is_showing());
        CHECK(p.show_count == 1); // never from inside the hide
        helix::ui::UpdateQueue::instance().drain();
        CHECK(p.show_count == 2);
        CHECK(ActionPromptManager::current_prompt_name() == "AFC Lane Error");
    }

    SECTION("not re-shown once the firmware ended it") {
        CHECK_FALSE(p.manager.closed_on_screen(PromptCloseKind::HotReload));
        p.manager.process_line("// action:prompt_end");
        helix::ui::UpdateQueue::instance().drain();
        CHECK(p.show_count == 1);
    }

    SECTION("not re-shown over a newer prompt") {
        CHECK_FALSE(p.manager.closed_on_screen(PromptCloseKind::HotReload));
        p.manager.process_line("// action:prompt_begin Next");
        p.manager.process_line("// action:prompt_show");
        REQUIRE(p.show_count == 2);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(p.show_count == 2);
    }
}

TEST_CASE("ActionPromptManager: closed_on_screen leaves a prompt that is not showing alone",
          "[action_prompt][state]") {
    ActionPromptManager manager;
    REQUIRE_FALSE(manager.closed_on_screen(PromptCloseKind::UserDismiss));
    REQUIRE(manager.get_state() == ActionPromptManager::State::IDLE);

    // A follow-up prompt still being built must survive a stale close.
    manager.process_line("// action:prompt_begin Next Step");
    REQUIRE_FALSE(manager.closed_on_screen(PromptCloseKind::UserDismiss));
    REQUIRE(manager.get_state() == ActionPromptManager::State::BUILDING);
    manager.process_line("// action:prompt_show");
    CHECK(manager.has_active_prompt());
}

// Line sink: lines from other threads are applied on the main thread

TEST_CASE_METHOD(LVGLTestFixture, "ActionPromptManager: the line sink applies lines only on drain",
                 "[action_prompt][threading]") {
    ActionPromptManager manager;
    auto feed = manager.make_line_sink();

    feed("// action:prompt_begin Filament Change");
    feed("ok");
    feed("// action:prompt_button Continue|RESUME|primary");
    feed("// action:prompt_show");

    // Nothing has touched the state yet: the caller's thread only queued.
    CHECK(manager.get_state() == ActionPromptManager::State::IDLE);

    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(manager.has_active_prompt());
    REQUIRE(manager.get_current_prompt() != nullptr);
    CHECK(manager.get_current_prompt()->title == "Filament Change");
    CHECK(manager.get_current_prompt()->buttons.size() == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "ActionPromptManager: queued lines are dropped once it is gone",
                 "[action_prompt][threading]") {
    (void)helix::async_lifetime::take_snapshot(); // clear earlier tests' skips
    std::function<void(const std::string&)> feed;
    {
        ActionPromptManager manager;
        feed = manager.make_line_sink();
        feed("// action:prompt_begin Gone"); // queued while alive
    }
    feed("// action:prompt_show"); // refused before it is queued
    helix::ui::UpdateQueue::instance().drain();

    // Both lines were skipped by the guard rather than run on a dead manager.
    uint64_t skipped = 0;
    for (const auto& entry : helix::async_lifetime::take_snapshot().entries) {
        if (entry.tag == "ActionPromptManager::process_line") {
            skipped = entry.count;
        }
    }
    CHECK(skipped == 2);
}
