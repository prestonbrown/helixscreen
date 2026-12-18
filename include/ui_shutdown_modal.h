// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_modal.h"
#include "ui_split_button.h"

#include "core/static_subject_registry.h"
#include "core/subject.h"

#include <spdlog/spdlog.h>

#include <cstdint>
#include <functional>

/// Scope a dual-scope split button acts on. The values are the dropdown
/// indices, so they must match the option order in shutdown_modal.xml
/// ("Both\nPrinter\nScreen").
namespace helix {
enum class ShutdownScope : uint32_t { Both = 0, Printer = 1, Screen = 2 };
} // namespace helix

/**
 * @file ui_shutdown_modal.h
 * @brief Scope-aware confirmation dialog for shutdown/reboot.
 *
 * Single subject drives the XML (multiple bind_flag bindings on one element
 * race — last observer wins — so we collapse scope×pending into one value):
 *
 *   shutdown_view_state:
 *     0 = single-scope confirm  (same host: one row of buttons)
 *     1 = dual-scope confirm    (separate hosts: Both / Printer / Screen rows)
 *     2 = screen shutting down  (progress spinner)
 *     3 = screen rebooting      (progress spinner)
 *     4 = printer shutting down (progress spinner)
 *     5 = printer rebooting     (progress spinner)
 *     6 = both shutting down    (progress spinner)
 *     7 = both rebooting        (progress spinner)
 *
 *   shutdown_status_unknown: 1 while the printer's job state is not known, so
 *   the confirm view warns that a print may be running.
 *
 *   shutdown_single_target: what the single-scope confirm text names,
 *   0 = this device, 1 = the printer (a screen that cannot power itself).
 *
 * In single-scope mode, both buttons invoke on_printer_*_cb_ — the host
 * running helixscreen IS the printer host, so Moonraker's machine.shutdown
 * brings the screen down with it.
 *
 * In dual-scope mode the widget composes the "both" callbacks itself
 * (printer Moonraker + local SystemPower), so the modal doesn't need to
 * know — it just fires the callback that was wired to each button.
 */
class ShutdownModal : public Modal {
  public:
    using ActionCallback = std::function<void()>;

    ShutdownModal() {
        init_subjects();
    }

    const char* get_name() const override {
        return "Shutdown";
    }
    const char* component_name() const override {
        return "shutdown_modal";
    }

    /// Single-scope (same host) — uses printer callbacks for both buttons.
    void set_single_callbacks(ActionCallback on_shutdown, ActionCallback on_reboot) {
        lv_subject_set_int(&single_target_subject_, 0);
        mode_ = Mode::Single;
        on_printer_shutdown_cb_ = std::move(on_shutdown);
        on_printer_reboot_cb_ = std::move(on_reboot);
        on_screen_shutdown_cb_ = nullptr;
        on_screen_reboot_cb_ = nullptr;
        on_both_shutdown_cb_ = nullptr;
        on_both_reboot_cb_ = nullptr;
        lv_subject_set_int(&view_state_subject_, 0);
    }

    /// Printer only (this screen cannot power its own host): the single-scope
    /// buttons, with the confirm text naming the printer instead of this device.
    void set_printer_only_callbacks(ActionCallback on_shutdown, ActionCallback on_reboot) {
        set_single_callbacks(std::move(on_shutdown), std::move(on_reboot));
        lv_subject_set_int(&single_target_subject_, 1);
    }

    /// Dual-scope (separate hosts) — six distinct callbacks: Both, Printer, Screen.
    /// Both split buttons open on @p default_scope every time the modal shows.
    void set_dual_callbacks(ActionCallback both_shutdown, ActionCallback both_reboot,
                            ActionCallback printer_shutdown, ActionCallback printer_reboot,
                            ActionCallback screen_shutdown, ActionCallback screen_reboot,
                            helix::ShutdownScope default_scope) {
        mode_ = Mode::Dual;
        default_scope_ = default_scope;
        on_both_shutdown_cb_ = std::move(both_shutdown);
        on_both_reboot_cb_ = std::move(both_reboot);
        on_printer_shutdown_cb_ = std::move(printer_shutdown);
        on_printer_reboot_cb_ = std::move(printer_reboot);
        on_screen_shutdown_cb_ = std::move(screen_shutdown);
        on_screen_reboot_cb_ = std::move(screen_reboot);
        lv_subject_set_int(&view_state_subject_, 1);
    }

    /// Show the "status not known" warning in the confirm view. Set before show().
    void set_status_unknown(bool unknown) {
        lv_subject_set_int(&status_unknown_subject_, unknown ? 1 : 0);
    }

    // Invoked from XML event callback free functions (registered in
    // shutdown_widget.cpp). Public so those free functions can reach them
    // after looking the modal up via the view root's user_data.
    void fire_screen_shutdown() {
        lv_subject_set_int(&view_state_subject_, 2);
        if (on_screen_shutdown_cb_)
            on_screen_shutdown_cb_();
    }
    void fire_screen_reboot() {
        lv_subject_set_int(&view_state_subject_, 3);
        if (on_screen_reboot_cb_)
            on_screen_reboot_cb_();
    }
    void fire_printer_shutdown() {
        lv_subject_set_int(&view_state_subject_, 4);
        if (on_printer_shutdown_cb_)
            on_printer_shutdown_cb_();
    }
    void fire_printer_reboot() {
        lv_subject_set_int(&view_state_subject_, 5);
        if (on_printer_reboot_cb_)
            on_printer_reboot_cb_();
    }
    void fire_both_shutdown() {
        lv_subject_set_int(&view_state_subject_, 6);
        if (on_both_shutdown_cb_)
            on_both_shutdown_cb_();
    }
    void fire_both_reboot() {
        lv_subject_set_int(&view_state_subject_, 7);
        if (on_both_reboot_cb_)
            on_both_reboot_cb_();
    }

  protected:
    void on_show() override {
        // Reset to confirm state for current mode; setter was called before show().
        lv_subject_set_int(&view_state_subject_, mode_ == Mode::Single ? 0 : 1);
        wire_cancel_button("btn_close");
        // Stamp this on the view root so XML event callbacks can walk up
        // from a clicked button and recover the owning modal instance.
        if (dialog_) {
            lv_obj_set_user_data(dialog_, this);
            // XML's selected= applies only at parse time, so without this a
            // scope the user narrowed to on a previous open would persist.
            if (mode_ == Mode::Dual) {
                const auto index = static_cast<uint32_t>(default_scope_);
                if (lv_obj_t* sb = lv_obj_find_by_name(dialog_, "split_restart")) {
                    ui_split_button_set_selected(sb, index);
                }
                if (lv_obj_t* sb = lv_obj_find_by_name(dialog_, "split_shutdown")) {
                    ui_split_button_set_selected(sb, index);
                }
            }
        }
    }

  private:
    enum class Mode { Single, Dual };
    Mode mode_ = Mode::Single;
    helix::ShutdownScope default_scope_ = helix::ShutdownScope::Screen;

    ActionCallback on_screen_shutdown_cb_;
    ActionCallback on_screen_reboot_cb_;
    ActionCallback on_printer_shutdown_cb_;
    ActionCallback on_printer_reboot_cb_;
    ActionCallback on_both_shutdown_cb_;
    ActionCallback on_both_reboot_cb_;

    static inline helix::Subject view_state_subject_{};
    static inline helix::Subject status_unknown_subject_{};
    static inline helix::Subject single_target_subject_{};
    static inline bool subjects_initialized_ = false;

    static void init_subjects() {
        if (subjects_initialized_)
            return;
        subjects_initialized_ = true;

        view_state_subject_.init_int(0);
        status_unknown_subject_.init_int(0);
        single_target_subject_.init_int(0);

        auto* scope = lv_xml_component_get_scope("shutdown_modal");
        if (scope) {
            lv_xml_register_subject(scope, "shutdown_view_state", &view_state_subject_);
            lv_xml_register_subject(scope, "shutdown_status_unknown", &status_unknown_subject_);
            lv_xml_register_subject(scope, "shutdown_single_target", &single_target_subject_);
        } else {
            spdlog::warn("[ShutdownModal] Component scope not found — "
                         "ensure shutdown_modal.xml is registered first");
        }

        StaticSubjectRegistry::instance().register_deinit("ShutdownModal", []() {
            if (!subjects_initialized_)
                return;
            if (auto* scope = lv_xml_component_find_scope("shutdown_modal")) {
                lv_xml_unregister_subject(scope, "shutdown_view_state");
                lv_xml_unregister_subject(scope, "shutdown_status_unknown");
                lv_xml_unregister_subject(scope, "shutdown_single_target");
            }
            view_state_subject_.reset();
            status_unknown_subject_.reset();
            single_target_subject_.reset();
            subjects_initialized_ = false;
        });
    }
};
