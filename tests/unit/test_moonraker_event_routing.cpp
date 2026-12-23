// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The routing table for Moonraker events (#1219): what each one shows, with the
// wizard up or a modal open. The caller translates the title on the main thread,
// so the titles here are the untranslated source strings.

#include "moonraker_event_routing.h"
#include "moonraker_events.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::decide_moonraker_event;
using helix::MoonrakerEventRoute;
using helix::MoonrakerEventSuppression;

TEST_CASE("Moonraker events route by type, wizard and open modal",
          "[moonraker][routing][1219][regression][api-key]") {
    using Type = MoonrakerEventType;
    using Route = MoonrakerEventRoute;
    using Why = MoonrakerEventSuppression;
    const MoonrakerEvent never_ready = helix::moonraker_event::klippy_never_ready();
    const struct {
        const char* name;
        Type type;
        bool is_error;
        bool wizard;
        bool modal;
        Route route;
        Why why;
        const char* title;
    } rows[] = {
        {"disconnected", Type::KLIPPY_DISCONNECTED, true, false, false, Route::RecoveryDisconnected,
         Why::None, nullptr},
        {"shutdown", Type::KLIPPY_SHUTDOWN, true, false, false, Route::RecoveryShutdown, Why::None,
         nullptr},
        {"Klippy never ready", never_ready.type, never_ready.is_error, false, false,
         Route::RecoveryDisconnected, Why::None, nullptr},
        {"disconnected in the wizard", Type::KLIPPY_DISCONNECTED, false, true, false,
         Route::RecoveryDisconnected, Why::None, nullptr},
        {"shutdown in the wizard", Type::KLIPPY_SHUTDOWN, true, true, false,
         Route::RecoveryShutdown, Why::None, nullptr},
        {"disconnected over a modal", Type::KLIPPY_DISCONNECTED, true, false, true,
         Route::RecoveryDisconnected, Why::None, nullptr},
        {"shutdown over a modal", Type::KLIPPY_SHUTDOWN, true, false, true, Route::RecoveryShutdown,
         Why::None, nullptr},
        {"connection failed", Type::CONNECTION_FAILED, true, false, false,
         Route::ConnectionFailedModal, Why::None, "Connection Failed"},
        {"connection failed over a modal", Type::CONNECTION_FAILED, true, false, true,
         Route::ErrorToast, Why::None, "Connection Failed"},
        {"connection failed in the wizard", Type::CONNECTION_FAILED, true, true, false,
         Route::Ignore, Why::Wizard, nullptr},
        {"connection failed in the wizard over a modal", Type::CONNECTION_FAILED, true, true, true,
         Route::Ignore, Why::Wizard, nullptr},
        {"RPC error", Type::RPC_ERROR, true, false, false, Route::ErrorToast, Why::None,
         "Request Failed"},
        {"RPC error in the wizard", Type::RPC_ERROR, true, true, false, Route::ErrorToast,
         Why::None, "Request Failed"},
        {"other error", Type::KLIPPY_READY, true, false, false, Route::ErrorToast, Why::None,
         "Printer Error"},
        {"deferred discovery", Type::DISCOVERY_DEFERRED, true, false, false, Route::Ignore,
         Why::DiscoveryDeferred, nullptr},
        {"Klipper ready", Type::KLIPPY_READY, false, false, false, Route::Ignore, Why::KlippyReady,
         nullptr},
        {"Klipper ready in the wizard over a modal", Type::KLIPPY_READY, false, true, true,
         Route::Ignore, Why::KlippyReady, nullptr},
        {"reconnected", Type::RECONNECTED, false, false, true, Route::SuccessToast, Why::None,
         nullptr},
        {"reconnected in the wizard", Type::RECONNECTED, false, true, false, Route::Ignore,
         Why::Wizard, nullptr},
        {"connection lost", Type::CONNECTION_LOST, false, false, true, Route::WarningToast,
         Why::None, nullptr},
        {"RPC warning", Type::RPC_ERROR, false, false, false, Route::WarningToast, Why::None,
         nullptr},
        {"login refused", Type::LOGIN_REFUSED, true, false, false, Route::LoginRefusedPrompt,
         Why::None, "Login Required"},
        {"login refused over a modal", Type::LOGIN_REFUSED, true, false, true,
         Route::LoginRefusedToast, Why::None, "Login Required"},
        {"login refused in the wizard", Type::LOGIN_REFUSED, true, true, false, Route::Ignore,
         Why::Wizard, nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto d = decide_moonraker_event(r.type, r.is_error, r.wizard, r.modal);
        CHECK(d.route == r.route);
        CHECK(d.suppressed_because == r.why);
        REQUIRE((d.title_tag != nullptr) == (r.title != nullptr));
        if (r.title) {
            CHECK(std::string(d.title_tag) == r.title);
        }
    }
}
