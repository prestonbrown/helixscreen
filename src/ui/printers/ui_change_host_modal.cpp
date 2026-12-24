// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_change_host_modal.h"

#include "ui_change_host_overlay.h"
#include "ui_modal.h"
#include "ui_next_tick.h"
#include "ui_printer_list_overlay.h"
#include "ui_printer_switch_menu.h"

#include "app_globals.h"
#include "config.h"
#include "core/error_reporting.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "lan_sweep.h"
#include "lvgl/lvgl.h"
#include "moonraker_events.h"
#include "moonraker_manager.h"
#include "moonraker_service.h"
#include "platform_info.h"
#include "printer_discovery_list.h"
#include "printer_print_state.h"
#include "printer_retarget.h"
#include "printer_state.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "utils/network_validation.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <string>
#include <utility>

using namespace helix;

// Connection-failed prompts

namespace helix::ui {

namespace {

/// The prompt still describes the connection: the user did not switch printers and it did
/// not come up meanwhile.
bool failure_still_current(const std::string& printer_id) {
    IMoonrakerClient* client = get_moonraker_client();
    return Config::get_instance()->get_active_printer_id() == printer_id &&
           !(client && client->get_connection_state() == ConnectionState::CONNECTED);
}

/// Offers @p moved, the printer found at a new address, in place of the plain prompt.
/// Returns the dialog, or nullptr when there is nothing to offer.
lv_obj_t* offer_moved_address(const std::string& title, const std::string& message,
                              const std::optional<DiscoveredPrinter>& moved,
                              const helix::ui::ConfirmOptions& opts, uint64_t generation);

/// The connection-failed prompt on screen, so a changed verdict replaces it and a
/// restored connection closes it. Every way the prompt closes clears it: each button
/// through forget_after(), a dismissal through on_dismiss, a replacement by hand.
struct OpenPrompt {
    lv_obj_t* dialog = nullptr;
    ConnectionFailedPrompt kind = ConnectionFailedPrompt::Unreachable;
    /// Which prompt this is: a button or dismissal of an earlier prompt, which can
    /// run after a later one opened, must not forget the later one.
    uint64_t generation = 0;
};

OpenPrompt& open_prompt() {
    static OpenPrompt p;
    return p;
}

uint64_t next_prompt_generation() {
    static uint64_t generation = 0;
    return ++generation;
}

void forget_prompt() {
    open_prompt().dialog = nullptr;
}

/// @p fn, run after the prompt of @p generation, if it is still the tracked one, is
/// forgotten.
helix::SharedCallback<void()> forget_after(uint64_t generation, std::function<void()> fn) {
    return [generation, fn = std::move(fn)]() {
        if (open_prompt().generation == generation) {
            forget_prompt();
        }
        if (fn) {
            fn();
        }
    };
}

void track_prompt(lv_obj_t* dialog, ConnectionFailedPrompt kind, uint64_t generation) {
    open_prompt().dialog = dialog;
    open_prompt().kind = kind;
    open_prompt().generation = generation;
}

/// Close the tracked prompt when it is still on the modal stack.
void hide_open_prompt() {
    lv_obj_t* dialog = open_prompt().dialog;
    forget_prompt();
    if (dialog && ModalStack::instance().backdrop_for(dialog)) {
        helix::ui::modal_hide(dialog);
    }
}

void reconnect_client() {
    if (auto* client = get_moonraker_client()) {
        client->force_reconnect();
    } else {
        spdlog::warn("[ChangeHost] Reconnect requested but no client is registered");
    }
}

std::string configured_host() {
    Config* cfg = Config::get_instance();
    return cfg->get<std::string>(cfg->df() + "moonraker_host", "");
}

/// Only when we POSITIVELY know the printer is this machine. The default host is
/// deliberately "" rather than "localhost": an unconfigured host is the one case where
/// changing the address is exactly the right action. Locality reads the ATTEMPTED host,
/// not the live endpoint: the prompt shows exactly when the connection failed, so the
/// moonraker_is_remote subject is still at its default (local) and would read every
/// remote host as this one.
bool configured_host_is_local() {
    const std::string host = configured_host();
    return !host.empty() && helix::is_moonraker_on_same_host(host);
}

ConnectionFailedPrompt current_prompt_kind() {
    return connection_failed_prompt(configured_host_is_local(),
                                    helix::moonraker_liveness::current_verdict(),
                                    helix::moonraker_service::restart_supported().value_or(false));
}

void restart_moonraker_from_prompt() {
    NOTIFY_INFO("{}", lv_tr("Restarting Moonraker..."));
    helix::moonraker_service::restart_async(
        [](helix::moonraker_service::Outcome outcome, const std::string& detail) {
            using helix::moonraker_service::Outcome;
            switch (outcome) {
            case Outcome::Restarted:
                NOTIFY_INFO("{}", lv_tr("Moonraker restarted. Reconnecting..."));
                reconnect_client();
                return;
            case Outcome::Unsupported:
                NOTIFY_ERROR("{}", lv_tr("HelixScreen has no way to restart Moonraker on this "
                                         "printer. Turn the printer off and on again."));
                return;
            case Outcome::TimedOut:
                NOTIFY_ERROR("{}", lv_tr("Moonraker did not restart in time. Turn the printer off "
                                         "and on again."));
                return;
            case Outcome::Failed:
                NOTIFY_ERROR("{}", fill_placeholders(lv_tr("Moonraker did not restart: {}"),
                                                     {detail.empty() ? "?" : detail}));
                return;
            }
        });
}

void present_connection_failed(const std::string& title, const std::string& message,
                               const std::optional<DiscoveredPrinter>& moved) {
    // Reconnect first: a wedged transport (reported on Android, where the
    // process outlives its sockets) cannot be revived from outside the app,
    // and a full teardown/rebuild re-resolves the host — the one thing the
    // auto-retry loop cannot do for a changed IP. The prompt's job is to
    // offer that action; address surgery stays one tap away but secondary.
    //
    // The declarative helpers close their own dialog once the callback
    // returns, so this only has to do the work. Closing the prompt through
    // Modal::get_top() instead would name whatever dialog is on top, which
    // is this prompt only by luck of ordering.
    const ConnectionFailedPrompt kind = current_prompt_kind();
    if (open_prompt().dialog && !ModalStack::instance().backdrop_for(open_prompt().dialog)) {
        forget_prompt(); // closed by something that does not report back, such as a teardown
    }
    if (open_prompt().dialog) {
        if (open_prompt().kind == kind) {
            spdlog::debug("[ChangeHost] The connection-failed prompt is already open");
            return;
        }
        hide_open_prompt();
    }
    spdlog::info(
        "[ChangeHost] Connection-failed prompt: {} (Moonraker verdict {})", static_cast<int>(kind),
        helix::moonraker_liveness::verdict_name(helix::moonraker_liveness::current_verdict()));

    const uint64_t generation = next_prompt_generation();
    const char* down_title = lv_tr("Moonraker Isn't Running");
    // Klipper prints from its own virtual SD card, so Moonraker's absence does not
    // stop a print; the last state the app saw says whether one is running.
    const bool printing =
        get_printer_state().print_state().get_print_lifecycle() == PrintState::Printing;
    auto down_message = [printing](const char* text) {
        std::string m = text;
        if (printing) {
            m += "\n\n";
            m += lv_tr("Your print keeps running.");
        }
        return m;
    };
    auto closed = [] { helix::moonraker_liveness::note_prompt_closed(); };
    lv_obj_t* dialog = nullptr;
    switch (kind) {
    case ConnectionFailedPrompt::MoonrakerDownRestart: {
        helix::ui::ConfirmOptions opts;
        opts.cancel_text = lv_tr("Close");
        opts.on_cancel = forget_after(generation, closed);
        opts.on_dismiss = forget_after(generation, closed);
        const std::string message =
            down_message(lv_tr("Moonraker has stopped on this printer, so HelixScreen cannot "
                               "reach Klipper. Restart it to reconnect."));
        dialog = helix::ui::modal_confirm(
            down_title, message.c_str(), ModalSeverity::Error, lv_tr("Restart Moonraker"),
            forget_after(generation, restart_moonraker_from_prompt), opts);
        break;
    }
    case ConnectionFailedPrompt::MoonrakerDownNoRestart: {
        helix::ui::AlertOptions opts;
        opts.on_dismiss = forget_after(generation, closed);
        const std::string message = down_message(
            lv_tr("Moonraker has stopped on this printer, and HelixScreen has no way to restart "
                  "it here. Turn the printer off and on again to restart it."));
        dialog = helix::ui::modal_alert(down_title, message.c_str(), ModalSeverity::Error,
                                        lv_tr("Reconnect"),
                                        forget_after(generation, reconnect_client), opts);
        break;
    }
    case ConnectionFailedPrompt::Unreachable:
    case ConnectionFailedPrompt::MoonrakerDownRemote: {
        // On a printer that runs HelixScreen itself, the address is not the
        // fault and "Change Address" is a trap: it walks the user into editing
        // a correct 127.0.0.1 while the real problem is a Moonraker service
        // that did not start. Retrying those services is the meaningful action.
        if (configured_host_is_local()) {
            helix::ui::AlertOptions opts;
            opts.on_dismiss = forget_after(generation, {});
            dialog = helix::ui::modal_alert(title.c_str(), message.c_str(), ModalSeverity::Error,
                                            lv_tr("Reconnect"),
                                            forget_after(generation, reconnect_client), opts);
            break;
        }
        std::string shown_title = title;
        std::string shown_message = message;
        if (kind == ConnectionFailedPrompt::MoonrakerDownRemote) {
            Config* cfg = Config::get_instance();
            const int port =
                cfg->get<int>(cfg->df() + "moonraker_port", helix::kDefaultMoonrakerPort);
            shown_title = down_title;
            shown_message = fill_placeholders(
                lv_tr("Moonraker isn't running on {}. Restart it on that machine, or turn the "
                      "printer off and on again."),
                {fmt::format("{}:{}", configured_host(), port)});
        }
        helix::ui::ConfirmOptions opts;
        // This prompt closes itself the moment this returns, so the host
        // form is never left stacked over a live error modal whose
        // buttons stay pressable behind it.
        opts.on_cancel = forget_after(generation, [] { show_change_host_page(); });
        opts.cancel_text = lv_tr("Change Address");
        opts.on_dismiss = forget_after(generation, {});

        dialog = offer_moved_address(shown_title, shown_message, moved, opts, generation);
        if (!dialog) {
            dialog = helix::ui::modal_confirm(shown_title.c_str(), shown_message.c_str(),
                                              ModalSeverity::Error, lv_tr("Reconnect"),
                                              forget_after(generation, reconnect_client), opts);
        }
        break;
    }
    }
    if (dialog) {
        track_prompt(dialog, kind, generation);
    }
}

/// A printer list the user is choosing from. A prompt popping over it takes the tap meant
/// for a row, and the list already shows each printer's connection.
bool printer_chooser_open() {
    return ContextMenu::active_as<PrinterSwitchMenu>() != nullptr ||
           get_printer_list_overlay().is_visible();
}

/// The newest failure reported while a chooser was open, shown once it closes if the user
/// stayed on the same printer and it is still not connected.
struct DeferredFailure {
    std::string title;
    std::string message;
    std::string printer_id;
    std::optional<DiscoveredPrinter> moved;
    bool held = false;
    lv_timer_t* timer = nullptr;
};

DeferredFailure& deferred_failure() {
    static DeferredFailure d;
    return d;
}

constexpr uint32_t kChooserPollMs = 300;

void defer_connection_failed(const std::string& title, const std::string& message,
                             const std::optional<DiscoveredPrinter>& moved) {
    DeferredFailure& d = deferred_failure();
    d.title = title;
    d.message = message;
    d.moved = moved;
    d.printer_id = Config::get_instance()->get_active_printer_id();
    d.held = true;
    if (d.timer) {
        return;
    }
    // TIMER_DTOR_OK: process-lifetime state with no owner object; the one-shot re-arms itself
    // while the chooser is open and is deleted by LVGL after its last run.
    d.timer = lv_timer_create(
        [](lv_timer_t* t) {
            if (printer_chooser_open()) {
                lv_timer_set_repeat_count(t, 1); // look again next period
                return;
            }
            // A one-shot, so LVGL deletes it once this returns.
            DeferredFailure& pending = deferred_failure();
            pending.timer = nullptr;
            if (!pending.held) {
                return; // dropped when the chooser closed on a selection
            }
            pending.held = false;
            if (!failure_still_current(pending.printer_id)) {
                spdlog::debug(
                    "[ChangeHost] Dropping a connection-failed prompt the user moved past");
                return;
            }
            present_connection_failed(pending.title, pending.message, pending.moved);
        },
        kChooserPollMs, nullptr);
    lv_timer_set_repeat_count(d.timer, 1);
}

void route_connection_failed(const std::string& title, const std::string& message,
                             const std::optional<DiscoveredPrinter>& moved) {
    if (printer_chooser_open()) {
        defer_connection_failed(title, message, moved);
        return;
    }
    present_connection_failed(title, message, moved);
}

// Rediscovery: an mDNS browse for the printer at a new address. The firmware has no
// mDNS (its MdnsDiscovery is inert) and no inet_pton, so there it is compiled out and
// the prompt always shows the address it has.

} // namespace

#if !defined(HELIX_PLATFORM_ESP32)

namespace {

lv_obj_t* offer_moved_address(const std::string& title, const std::string& message,
                              const std::optional<DiscoveredPrinter>& moved,
                              const helix::ui::ConfirmOptions& opts, uint64_t generation) {
    // Offered, never adopted silently: a hostname is not unique, and a lookalike printer
    // answering while this one is off would otherwise take its jobs.
    if (!moved) {
        return nullptr;
    }
    const std::string address = fmt::format("{}:{}", moved->ip_address, moved->port);
    const std::string body =
        message + "\n\n" + fill_placeholders(lv_tr("Found {} at {}."), {moved->name, address});
    auto use_new = [host = moved->ip_address, port = static_cast<int>(moved->port),
                    printer_id = Config::get_instance()->get_active_printer_id()] {
        // The prompt can outlive a printer switch; the address belongs to this one only.
        if (!failure_still_current(printer_id)) {
            spdlog::info("[ChangeHost] Not applying {}:{}: the printer changed or "
                         "reconnected while the prompt was open",
                         host, port);
            return;
        }
        store_active_printer_address(host, port);
        // Past the prompt's exit animation, like the host page's Save.
        helix::ui::queue_update("ChangeHost::use_rediscovered",
                                [] { retarget_printer_connection(); });
    };
    return helix::ui::modal_confirm(title.c_str(), body.c_str(), ModalSeverity::Error,
                                    lv_tr("Use New Address"), forget_after(generation, use_new),
                                    opts);
}

std::string normalized_hostname(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return short_hostname(std::move(name));
}

/// The one browse a failure escalation runs; `mdns` is set while it is in flight.
struct Rediscovery {
    std::function<std::unique_ptr<IMdnsDiscovery>()> source;
    std::unique_ptr<IMdnsDiscovery> mdns;
    std::string title;
    std::string message;
    std::string printer_id;
};

Rediscovery& rediscovery() {
    static Rediscovery r;
    return r;
}

void finish_rediscovery() {
    Rediscovery& r = rediscovery();
    const std::vector<DiscoveredPrinter> found = r.mdns->get_discovered_printers();
    r.mdns->stop_discovery();
    r.mdns.reset();
    if (!failure_still_current(r.printer_id)) {
        spdlog::debug("[ChangeHost] Dropping a connection-failed prompt the user moved past");
        return;
    }

    Config* cfg = Config::get_instance();
    const std::string host = cfg->get<std::string>(cfg->df() + "moonraker_host", "");
    const int port = cfg->get<int>(cfg->df() + "moonraker_port", helix::kDefaultMoonrakerPort);
    const auto moved =
        find_moved_printer(found, host, port,
                           {cfg->get<std::string>(cfg->df() + wizard::kHostname, ""),
                            cfg->get<std::string>(cfg->df() + wizard::PRINTER_NAME, "")});
    if (moved) {
        spdlog::info("[ChangeHost] {}:{} unreachable; mDNS finds '{}' at {}:{}", host, port,
                     moved->hostname, moved->ip_address, moved->port);
    } else {
        spdlog::info("[ChangeHost] mDNS browse found {} Moonraker(s), none of them this printer "
                     "at a new address",
                     found.size());
    }
    route_connection_failed(r.title, r.message, moved);
}

/// Browses once before the prompt shows, so it can offer the printer's new address.
/// Returns false when there is nothing to browse and the prompt should show now.
bool start_rediscovery(const std::string& title, const std::string& message) {
    Rediscovery& r = rediscovery();
    Config* cfg = Config::get_instance();
    const std::string host = cfg->get<std::string>(cfg->df() + "moonraker_host", "");
    if (!r.source || host.empty() || helix::is_moonraker_on_same_host(host)) {
        return false;
    }
    if (r.mdns) {
        spdlog::debug("[ChangeHost] A browse is already in flight for this failure");
        return true;
    }
    r.mdns = r.source();
    if (!r.mdns) {
        return false;
    }
    r.title = title;
    r.message = message;
    r.printer_id = cfg->get_active_printer_id();
    spdlog::info("[ChangeHost] Browsing mDNS for {} before the connection-failed prompt", host);
    r.mdns->start_discovery({});
    // TIMER_DTOR_OK: process-lifetime state with no owner object; a one-shot LVGL deletes.
    lv_timer_t* t =
        lv_timer_create([](lv_timer_t*) { finish_rediscovery(); }, kRediscoveryWindowMs, nullptr);
    lv_timer_set_repeat_count(t, 1);
    return true;
}

} // namespace

std::optional<DiscoveredPrinter> find_moved_printer(const std::vector<DiscoveredPrinter>& found,
                                                    const std::string& saved_host, int saved_port,
                                                    const std::vector<std::string>& identities) {
    // A saved name re-resolves to wherever the printer went; swapping it for the literal IP
    // mDNS reports would trade an address that heals for one that cannot.
    in_addr v4{};
    in6_addr v6{};
    if (inet_pton(AF_INET, saved_host.c_str(), &v4) != 1 &&
        inet_pton(AF_INET6, saved_host.c_str(), &v6) != 1) {
        return std::nullopt;
    }
    std::vector<std::string> names;
    for (const auto& id : identities) {
        if (!id.empty()) {
            names.push_back(normalized_hostname(id));
        }
    }
    const DiscoveredPrinter* moved = nullptr;
    int matches = 0;
    for (const auto& p : found) {
        if (std::find(names.begin(), names.end(), normalized_hostname(p.hostname)) == names.end()) {
            continue;
        }
        if (p.ip_address == saved_host && p.port == saved_port) {
            return std::nullopt;
        }
        moved = &p;
        ++matches;
    }
    if (matches != 1) {
        return std::nullopt;
    }
    return *moved;
}

void set_printer_rediscovery_source(std::function<std::unique_ptr<IMdnsDiscovery>()> source) {
    rediscovery().source = std::move(source);
}

#else // HELIX_PLATFORM_ESP32

namespace {

lv_obj_t* offer_moved_address(const std::string&, const std::string&,
                              const std::optional<DiscoveredPrinter>&,
                              const helix::ui::ConfirmOptions&, uint64_t) {
    return nullptr;
}

bool start_rediscovery(const std::string&, const std::string&) {
    return false;
}

} // namespace

std::optional<DiscoveredPrinter> find_moved_printer(const std::vector<DiscoveredPrinter>&,
                                                    const std::string&, int,
                                                    const std::vector<std::string>&) {
    return std::nullopt;
}

void set_printer_rediscovery_source(std::function<std::unique_ptr<IMdnsDiscovery>()>) {}

#endif // HELIX_PLATFORM_ESP32

namespace {

void begin_connection_failed(const std::string& title, const std::string& message) {
    if (!start_rediscovery(title, message)) {
        route_connection_failed(title, message, std::nullopt);
    }
}

} // namespace

void drop_held_connection_failed() {
    DeferredFailure& d = deferred_failure();
    if (d.held) {
        spdlog::debug("[ChangeHost] Dropping the held connection-failed prompt: the user chose "
                      "a printer");
    }
    d.held = false;
}

ConnectionFailedPrompt connection_failed_prompt(bool same_host,
                                                helix::moonraker_liveness::Verdict verdict,
                                                bool restart_supported) {
    using helix::moonraker_liveness::Verdict;
    if (same_host && verdict == Verdict::NotRunning) {
        return restart_supported ? ConnectionFailedPrompt::MoonrakerDownRestart
                                 : ConnectionFailedPrompt::MoonrakerDownNoRestart;
    }
    if (!same_host && verdict == Verdict::NotRunningRemote) {
        return ConnectionFailedPrompt::MoonrakerDownRemote;
    }
    return ConnectionFailedPrompt::Unreachable;
}

void present_moonraker_down_prompt() {
    // The title and message are the client's own, shown only when the verdict went back
    // to Unreachable between the monitor's call and this one.
    Config* cfg = Config::get_instance();
    const std::string endpoint =
        fmt::format("{}:{}", configured_host(),
                    cfg->get<int>(cfg->df() + "moonraker_port", helix::kDefaultMoonrakerPort));
    const char* message =
        configured_host_is_local()
            ? lv_tr("Moonraker is not responding at {}. It runs on this printer, so check that "
                    "the Klipper and Moonraker services started.")
            : lv_tr("Unable to reach printer at {}. Check that the printer is powered on and "
                    "that this address is correct.");
    route_connection_failed(lv_tr("Connection Failed"), fill_placeholders(message, {endpoint}),
                            std::nullopt);
}

void close_connection_failed_prompt() {
    hide_open_prompt();
}

void show_connection_failed_modal(const std::string& title, const std::string& message) {
    // Callers include MoonrakerClient::on_ws_close on the libhv event-loop
    // thread. Everything below touches LVGL, so hop to the main thread first.
    helix::ui::queue_update("ui_change_host_modal::show_connection_failed_modal",
                            [title, message]() { begin_connection_failed(title, message); });
}

} // namespace helix::ui
