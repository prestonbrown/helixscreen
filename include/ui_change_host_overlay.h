// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "form_panel_overlay.h"
#include "lan_sweep.h"
#include "mdns_discovery.h"
#include "moonraker_liveness.h"
#include "printer_discovery_list.h"
#include "subject_managed_panel.h"
#include "utils/network_validation.h"

#include <functional>
#include <memory>
#include <string>

namespace helix::ui {

/// Writes the active printer's host and port to its config and refreshes what depends on the
/// host. The caller moves the client to it.
void store_active_printer_address(const std::string& host, int port);

/**
 * @brief Open the Change Host page from anywhere, with the standard reconnect
 *
 * Its subjects have fixed XML names, so exactly one owner may exist; this holds it. The
 * reconnect sequence (retarget the connection to the saved host) lives here rather than at
 * each call site so the settings row and the connection-failed prompt cannot drift apart.
 *
 * @param extra_on_complete Optional caller-specific work, run on save only
 *                          (e.g. the settings panel refreshing its host label)
 */
void show_change_host_page(std::function<void(bool changed)> extra_on_complete = nullptr);

/**
 * @brief Open the same page for adding a printer
 *
 * Starts from an empty host and key and writes nothing to the active printer's config: Save
 * hands the tested host, port and entered API key to `on_add`, deferred past the page's exit.
 * Test Connection never moves the live client, so leaving any other way leaves it alone too.
 */
void show_add_printer_page(
    std::function<bool(const std::string& host, int port, const std::string& api_key)> on_add);

/**
 * Slide-in form for a Moonraker address: host, port, API key, Test Connection and Save in the
 * header. A printer found on the network can fill host and port. Changing the active printer
 * needs a passed test before Save; adding one does not, after a question.
 *
 * Back with edits asks once before it drops them (FormPanelOverlay).
 */
class ChangeHostOverlay : public FormPanelOverlay {
  public:
    using CompletionCallback = std::function<void(bool changed)>;
    /// Returns whether it switched to a printer: a switch retargets the client itself.
    using AddCallback =
        std::function<bool(const std::string& host, int port, const std::string& api_key)>;

    ChangeHostOverlay() = default;
    ~ChangeHostOverlay() override;

    /// With @p on_add set the page adds a printer instead of changing the active one's host.
    /// A page that is already up is left as it is.
    bool open(CompletionCallback on_changed, AddCallback on_add = nullptr);

    [[nodiscard]] const char* get_name() const override {
        return "Change Host";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "change_host_overlay";
    }
    /// A form: its fields live only in the widgets, so every open builds a fresh tree.
    bool keep_tree_when_closed() const override {
        return false;
    }
    /// The prompts and rows that open it belong to the screen under it, which stays as it is.
    bool keeps_covered_view_running() const override {
        return true;
    }
    void init_subjects() override;
    void register_callbacks() override;
    HELIX_KIND_TAG(ChangeHostOverlay)

  protected:
    void before_show() override;
    void repopulate() override {
        before_show();
    }
    void on_dismissed() override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    /// StatusKind: which icon the status line shows (change_host_overlay.xml)
    enum class StatusKind : int { None = 0, Testing = 1, Success = 2, Warning = 3, Error = 4 };

    void handle_test_connection();
    void handle_save();
    void update_save_lock();
    void commit_add(const std::string& host, int port, const std::string& api_key);
    void set_status(StatusKind kind, const char* text);
    /// Shows the reason and returns false when the host or port cannot be used.
    bool input_valid(const char* ip, const std::string& port_clean);
    /// The API key field, trimmed; blank means the printer takes none.
    std::string entered_api_key();
    void on_test_success(const std::string& host,
                         const helix::MoonrakerConnectionTest::Result& result);
    void on_test_failure(const helix::MoonrakerConnectionTest::Result& result);
    void start_discovery();
    void stop_discovery();
    void show_discovered(const std::vector<helix::DiscoveredPrinter>& printers);
    void handle_printer_picked(lv_obj_t* dropdown);
    /// The discovered-printers dropdown, or nullptr when the page is not up.
    lv_obj_t* printer_dropdown();
    static void on_input_changed_cb(lv_observer_t* observer, lv_subject_t* subject);

    SubjectManager subjects_;
    helix::Subject host_ip_subject_{};
    helix::Subject host_port_subject_{};
    /// The active printer's Moonraker API key; the field is masked until revealed.
    helix::Subject api_key_subject_{};
    helix::Subject testing_subject_{};
    helix::Subject validated_subject_{};
    helix::Subject adding_subject_{};
    /// Save is held disabled: changing a host needs a passed test, adding one does not.
    helix::Subject save_locked_subject_{};
    /// 1 while printer discovery runs: shows the discovered-printers dropdown.
    helix::Subject discovery_active_subject_{};
    helix::Subject status_kind_subject_{};
    helix::Subject status_text_subject_{};
    /// The header title: Host, or Add Printer.
    helix::Subject title_subject_{};

    char host_ip_buf_[256] = {0};
    char host_port_buf_[8] = {0};
    char api_key_buf_[80] = {0};
    char status_text_buf_[256] = {0};
    char title_buf_[64] = {0};

    /// What the fields held when the page opened; Back asks only when they differ.
    std::string initial_host_;
    std::string initial_port_;
    std::string initial_key_;

    /// Where the port field's value came from; moonraker_ports_to_try() decides from it.
    helix::PortOrigin port_origin_ = helix::PortOrigin::FilledIn;
    /// Set while the page writes the port field itself, so the write is not an edit.
    bool port_set_by_app_ = false;
    /// Test Connection; never touches the live client.
    helix::MoonrakerConnectionTest connection_test_;

    // Printer discovery (mDNS + LAN sweep) while the page is open
    std::unique_ptr<helix::IMdnsDiscovery> discovery_;
    helix::DiscoveredPrinterDropdown discovered_;
    helix::AsyncLifetimeGuard discovery_lifetime_;

    CompletionCallback completion_callback_;
    AddCallback add_callback_;

    // Input change observers (reset validation on edit)
    ObserverGuard host_ip_observer_;
    ObserverGuard host_port_observer_;
    ObserverGuard api_key_observer_;
};

} // namespace helix::ui
