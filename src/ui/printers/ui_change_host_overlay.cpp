// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_change_host_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_next_tick.h"

#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "host_identity.h"
#include "moonraker_auth.h"
#include "printer_retarget.h"
#include "ui/ui_widget_helpers.h"
#include "utils/network_validation.h"

#include <spdlog/spdlog.h>

#include <string>
#include <utility>

using namespace helix;

namespace helix::ui {

void store_active_printer_address(const std::string& host, int port) {
    Config* config = Config::get_instance();
    config->set(config->df() + "moonraker_host", host);
    config->set(config->df() + "moonraker_port", port);
    config->save();
    spdlog::info("[ChangeHostOverlay] Saved new host: {}:{}", host, port);
    // moonraker_host changed — flush the same-host detection cache so the
    // shutdown widget picks up the new value on next open.
    helix::invalidate_host_identity_cache();
}

ChangeHostOverlay::~ChangeHostOverlay() {
    host_ip_observer_.release();
    host_port_observer_.release();
    api_key_observer_.release();
}

// Subjects and callbacks

void ChangeHostOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_STRING(host_ip_subject_, host_ip_buf_, "", "change_host_ip", subjects_);
    UI_MANAGED_SUBJECT_STRING(host_port_subject_, host_port_buf_,
                              std::to_string(kDefaultMoonrakerPort).c_str(), "change_host_port",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(api_key_subject_, api_key_buf_, "", "change_host_api_key", subjects_);
    UI_MANAGED_SUBJECT_INT(testing_subject_, 0, "change_host_testing", subjects_);
    UI_MANAGED_SUBJECT_INT(validated_subject_, 0, "change_host_validated", subjects_);
    UI_MANAGED_SUBJECT_INT(adding_subject_, 0, "change_host_adding", subjects_);
    UI_MANAGED_SUBJECT_INT(save_locked_subject_, 1, "change_host_save_locked", subjects_);
    UI_MANAGED_SUBJECT_INT(discovery_active_subject_, 0, "change_host_discovery_active", subjects_);
    UI_MANAGED_SUBJECT_INT(status_kind_subject_, static_cast<int>(StatusKind::None),
                           "change_host_status_kind", subjects_);
    UI_MANAGED_SUBJECT_STRING(status_text_subject_, status_text_buf_, "", "change_host_status_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(title_subject_, title_buf_, "", "change_host_title", subjects_);
}

void ChangeHostOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_change_host_test",
         [](lv_event_t* e) {
             if (auto* self = from_event<ChangeHostOverlay>(e))
                 self->handle_test_connection();
         }},
        {"on_change_host_save",
         [](lv_event_t* e) {
             if (auto* self = from_event<ChangeHostOverlay>(e))
                 self->handle_save();
         }},
        {"on_change_host_printer_picked",
         [](lv_event_t* e) {
             if (auto* self = from_event<ChangeHostOverlay>(e))
                 self->handle_printer_picked(static_cast<lv_obj_t*>(lv_event_get_target(e)));
         }},
        {"on_change_host_dropdown_closed",
         [](lv_event_t* e) {
             if (auto* self = from_event<ChangeHostOverlay>(e)) {
                 self->discovered_.closed(self->discovery_lifetime_.token(),
                                          [self]() { return self->printer_dropdown(); });
             }
         }},
    });
}

// Opening and closing

bool ChangeHostOverlay::open(CompletionCallback on_changed, AddCallback on_add) {
    if (is_visible()) {
        if (helix::nav::is_open(get_root())) {
            return true;
        }
        // A tree the nav stack no longer holds was torn down behind the page.
        destroy_overlay_ui();
    }
    ensure_subjects();

    completion_callback_ = std::move(on_changed);
    add_callback_ = std::move(on_add);
    const bool adding = static_cast<bool>(add_callback_);
    lv_subject_set_int(&adding_subject_, adding ? 1 : 0);
    lv_subject_set_string(&title_subject_, adding ? lv_tr("Add Printer") : lv_tr("Host"));

    // A new printer starts empty; otherwise the fields show the active printer's host.
    Config* config = Config::get_instance();
    const std::string host =
        adding ? std::string{} : config->get<std::string>(config->df() + "moonraker_host", "");
    const int port =
        adding ? helix::kDefaultMoonrakerPort
               : config->get<int>(config->df() + "moonraker_port", helix::kDefaultMoonrakerPort);
    lv_subject_set_string(&host_ip_subject_, host.c_str());
    lv_subject_set_string(&host_port_subject_, std::to_string(port).c_str());
    // The key belongs to the active printer's entry; a printer being added starts without one.
    const std::string api_key = adding ? std::string{} : active_printer_credential().api_key;
    lv_subject_set_string(&api_key_subject_, api_key.c_str());

    lv_subject_set_int(&testing_subject_, 0);
    lv_subject_set_int(&validated_subject_, 0);
    update_save_lock();
    set_status(StatusKind::None, "");
    return show(lv_screen_active());
}

void ChangeHostOverlay::before_show() {
    FormPanelOverlay::before_show();

    initial_host_ = lv_subject_get_string(&host_ip_subject_);
    initial_port_ = lv_subject_get_string(&host_port_subject_);
    initial_key_ = lv_subject_get_string(&api_key_subject_);

    // Observe text input changes to invalidate validation when user edits. The guards are
    // dropped when the page goes, not left to widget deletion timing.
    host_ip_observer_ = ObserverGuard(&host_ip_subject_, on_input_changed_cb, this);
    host_port_observer_ = ObserverGuard(&host_port_subject_, on_input_changed_cb, this);
    api_key_observer_ = ObserverGuard(&api_key_subject_, on_input_changed_cb, this);
    // Adding an observer notifies it once; the field still holds the filled-in port.
    port_origin_ = helix::PortOrigin::FilledIn;

    start_discovery();
}

void ChangeHostOverlay::on_dismissed() {
    stop_discovery();
    connection_test_.cancel();
    // Remove observers now rather than relying on auto-removal when the tree is deleted.
    host_ip_observer_.reset();
    host_port_observer_.reset();
    api_key_observer_.reset();
    spdlog::debug("[ChangeHostOverlay] dismissed");
}

bool ChangeHostOverlay::form_dirty() const {
    return get_root() != nullptr &&
           (initial_host_ != lv_subject_get_string(const_cast<lv_subject_t*>(&host_ip_subject_)) ||
            initial_port_ !=
                lv_subject_get_string(const_cast<lv_subject_t*>(&host_port_subject_)) ||
            initial_key_ != lv_subject_get_string(const_cast<lv_subject_t*>(&api_key_subject_)));
}

// Test Connection

void ChangeHostOverlay::handle_test_connection() {
    const char* ip = lv_subject_get_string(&host_ip_subject_);
    std::string port_clean = sanitize_port(lv_subject_get_string(&host_port_subject_));

    spdlog::debug("[ChangeHostOverlay] Test connection: {}:{}", ip ? ip : "", port_clean);

    lv_subject_set_int(&validated_subject_, 0);
    update_save_lock();

    if (!input_valid(ip, port_clean)) {
        return;
    }

    lv_subject_set_int(&testing_subject_, 1);
    set_status(StatusKind::Testing, "Testing connection...");

    // The live client stays on the saved printer: only Save moves it.
    const std::string host(helix::text_io::trim(ip));
    connection_test_.start(
        host, moonraker_ports_to_try(port_clean, port_origin_),
        [this, host](const MoonrakerConnectionTest::Result& result) {
            if (result.reached) {
                on_test_success(host, result);
            } else {
                on_test_failure(result);
            }
        },
        entered_api_key());
}

void ChangeHostOverlay::on_test_success(const std::string& host,
                                        const MoonrakerConnectionTest::Result& result) {
    spdlog::info("[ChangeHostOverlay] Moonraker answered at {}:{}", host, result.port);

    if (!is_visible())
        return;

    // A fallback port is where Moonraker answered, so the field and Save carry it.
    const std::string port_text = std::to_string(result.port);
    if (sanitize_port(lv_subject_get_string(&host_port_subject_)) != port_text) {
        port_set_by_app_ = true;
        lv_subject_set_string(&host_port_subject_, port_text.c_str());
        port_set_by_app_ = false;
    }

    lv_subject_set_int(&testing_subject_, 0);
    if (result.login_required) {
        // Saving an address Moonraker refuses would leave the screen empty.
        set_status(result.key_sent ? StatusKind::Error : StatusKind::Warning,
                   connection_test_status(host, result).c_str());
        return;
    }
    set_status(StatusKind::Success, connection_test_status(host, result).c_str());
    lv_subject_set_int(&validated_subject_, 1);
    update_save_lock();

    spdlog::info("[ChangeHostOverlay] Test passed, Save enabled");
}

void ChangeHostOverlay::on_test_failure(const MoonrakerConnectionTest::Result& result) {
    spdlog::warn("[ChangeHostOverlay] Test connection failed");

    if (!is_visible())
        return;

    set_status(StatusKind::Error, connect_failure_status(result.failure, result.tried).c_str());
    lv_subject_set_int(&testing_subject_, 0);

    spdlog::debug("[ChangeHostOverlay] Test failed, keeping Save disabled");
}

bool ChangeHostOverlay::input_valid(const char* ip, const std::string& port_clean) {
    if (!ip || strlen(ip) == 0) {
        set_status(StatusKind::None, "Please enter a host address");
        return false;
    }
    if (!is_valid_ip_or_hostname(ip)) {
        set_status(StatusKind::Error, "Invalid IP address or hostname");
        return false;
    }
    if (!is_valid_port(port_clean)) {
        set_status(StatusKind::Error, "Invalid port (must be 1-65535)");
        return false;
    }
    if (const std::string problem = api_key_problem(entered_api_key()); !problem.empty()) {
        set_status(StatusKind::Error, problem.c_str());
        return false;
    }
    return true;
}

std::string ChangeHostOverlay::entered_api_key() {
    return std::string(helix::text_io::trim(lv_subject_get_string(&api_key_subject_)));
}

// Save

void ChangeHostOverlay::handle_save() {
    spdlog::debug("[ChangeHostOverlay] Save clicked");
    if (!begin_save()) {
        return;
    }

    const char* ip = lv_subject_get_string(&host_ip_subject_);
    std::string port_clean = sanitize_port(lv_subject_get_string(&host_port_subject_));

    // Save anyway skips the connection test, never the address check.
    if (!input_valid(ip, port_clean)) {
        end_save();
        return;
    }

    // Validate port before saving (defensive — should already be validated)
    const auto parsed_port = helix::text_io::parse_leading<int>(port_clean);
    if (!parsed_port) {
        spdlog::error("[ChangeHostOverlay] Invalid port '{}'", port_clean);
        end_save();
        return;
    }
    const int port = *parsed_port;

    const std::string host(helix::text_io::trim(ip));
    if (add_callback_) {
        if (lv_subject_get_int(&validated_subject_) != 0) {
            commit_add(host, port, entered_api_key());
            return;
        }
        // Untested, failed or still testing: the printer may be off right now, so adding it
        // anyway is allowed, after asking.
        helix::ui::ConfirmOptions options;
        options.owner_token = object_lifetime_.token();
        options.on_cancel = [this] { end_save(); };
        options.on_dismiss = [this] { end_save(); };
        helix::ui::modal_confirm(
            lv_tr("Add Printer"), lv_tr("Can't reach this printer. Save anyway?"),
            ModalSeverity::Warning, lv_tr("Save"),
            [this, host, port, api_key = entered_api_key()] { commit_add(host, port, api_key); },
            options);
        return;
    }

    // Save to config; the completion callback moves the client to it, once the page is gone
    // so the reconnection flood does not overlap its slide-out.
    set_active_printer_api_key(entered_api_key());
    store_active_printer_address(host, port);
    auto callback = std::move(completion_callback_);
    completion_callback_ = nullptr;
    helix::nav::go_back_then("ChangeHostOverlay::saved", [callback]() {
        if (callback) {
            callback(true);
        }
    });
}

void ChangeHostOverlay::commit_add(const std::string& host, int port, const std::string& api_key) {
    // The caller runs on the tick after the pop, outside any UpdateQueue drain, where a switch
    // runs in place and its answer is final.
    auto on_add = add_callback_;
    helix::nav::go_back_then("ChangeHostOverlay::added", [on_add, host, port, api_key]() {
        helix::ui::run_next_tick([on_add, host, port, api_key]() { on_add(host, port, api_key); });
    });
}

void ChangeHostOverlay::update_save_lock() {
    const bool locked =
        lv_subject_get_int(&adding_subject_) == 0 && lv_subject_get_int(&validated_subject_) == 0;
    lv_subject_set_int(&save_locked_subject_, locked ? 1 : 0);
}

// Status Display

void ChangeHostOverlay::set_status(StatusKind kind, const char* text) {
    // The status line's icon and text bind these
    lv_subject_set_int(&status_kind_subject_, static_cast<int>(kind));
    lv_subject_set_string(&status_text_subject_, text ? text : "");
}

// Synchronous, and on_dismissed() and the destructor drop the guards, so `self` is alive here.
void ChangeHostOverlay::on_input_changed_cb(lv_observer_t* observer, lv_subject_t* subject) {
    auto* self = static_cast<ChangeHostOverlay*>(lv_observer_get_user_data(observer));
    // The page's own write of a probed port is not an edit.
    if (self->port_set_by_app_) {
        return;
    }
    if (subject == &self->host_port_subject_) {
        self->port_origin_ = helix::PortOrigin::Typed;
    }
    // A status line describes the address it was shown for, so an edit clears it.
    self->set_status(StatusKind::None, "");
    if (lv_subject_get_int(&self->validated_subject_) != 0) {
        lv_subject_set_int(&self->validated_subject_, 0);
        self->update_save_lock();
        spdlog::debug("[ChangeHostOverlay] Input changed, validation reset");
    }
}

// Printer Discovery

void ChangeHostOverlay::start_discovery() {
    stop_discovery();
    discovery_ = helix::make_printer_discovery();
    lv_subject_set_int(&discovery_active_subject_, discovery_ ? 1 : 0);
    if (!discovery_) {
        return;
    }
    show_discovered({});
    // Discovery calls back on the main thread; stop_discovery() runs before this page
    // goes away.
    auto tok = discovery_lifetime_.token();
    discovery_->start_discovery([this, tok](const std::vector<helix::DiscoveredPrinter>& found) {
        if (tok.expired()) {
            return;
        }
        show_discovered(found);
    });
}

void ChangeHostOverlay::stop_discovery() {
    discovery_lifetime_.invalidate();
    if (discovery_) {
        discovery_->stop_discovery();
        discovery_.reset();
    }
    discovered_.clear();
}

lv_obj_t* ChangeHostOverlay::printer_dropdown() {
    return get_root() ? helix::ui::find_required(get_root(), "printer_dropdown", get_name())
                      : nullptr;
}

void ChangeHostOverlay::show_discovered(const std::vector<helix::DiscoveredPrinter>& printers) {
    discovered_.update(printer_dropdown(), printers, discovery_ && discovery_->is_discovering());
}

void ChangeHostOverlay::handle_printer_picked(lv_obj_t* dropdown) {
    const helix::DiscoveredPrinter* picked = discovered_.selected(dropdown);
    if (!picked) {
        return;
    }
    spdlog::info("[ChangeHostOverlay] Picked discovered printer {}:{}", picked->ip_address,
                 picked->port);
    const std::string host = picked->ip_address;
    const std::string port = std::to_string(picked->port);
    lv_subject_set_string(&host_ip_subject_, host.c_str());
    // The discovered port is where Moonraker answered, not something the user typed.
    port_set_by_app_ = true;
    lv_subject_set_string(&host_port_subject_, port.c_str());
    port_set_by_app_ = false;
    port_origin_ = helix::PortOrigin::Discovered;
}

// Entry points

namespace {

// The subjects have fixed XML names, so both entry points share one owner. The instance
// outlives the page it shows: a switch runs on the tick after the page closes.
ChangeHostOverlay& shared_change_host_overlay() {
    return helix::lazy_global<ChangeHostOverlay>("ChangeHostOverlay");
}

} // namespace

void show_add_printer_page(
    std::function<bool(const std::string& host, int port, const std::string& api_key)> on_add) {
    shared_change_host_overlay().open(nullptr, std::move(on_add));
}

void show_change_host_page(std::function<void(bool changed)> extra_on_complete) {
    shared_change_host_overlay().open(
        [extra = std::move(extra_on_complete)](bool changed) {
            if (!changed) {
                return;
            }
            if (extra) {
                extra(true);
            }
            // A new host is a different printer.
            retarget_printer_connection();
        },
        nullptr);
}

} // namespace helix::ui
