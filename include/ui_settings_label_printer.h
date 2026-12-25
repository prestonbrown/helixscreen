// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "bluetooth_plugin.h"
#include "bt_discovery_run.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "mdns_discovery.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "usb_printer_detector.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace helix::settings {

/**
 * What Label Printer settings offers for the stored settings, as its dropdowns show it.
 * The page and Web Setup both read it; each apply_* below is what the page's row runs.
 */
struct LabelPrinterChoices {
    std::vector<std::string> types; ///< connection type keys, in the Type dropdown's order
    int type = 0;                   ///< index of the stored type in @ref types
    std::vector<std::string> sizes; ///< the printer's size names; empty where it detects them
    int size = 0;                   ///< the stored size index, inside @ref sizes
    bool qr_only = false;           ///< the stored size is too small for text: QR Only
    int preset = 0;                 ///< the stored LabelPreset
    int label_count_max = 0;        ///< labels on the sheet; 0 unless an IPP sheet printer
    int label_count = 1;            ///< the stored count, inside 1..label_count_max
};

/// The connection type keys this device offers: network, usb, and bluetooth where the
/// device has Bluetooth.
std::vector<std::string> label_printer_types();

/// A connection type's English name, as the Type dropdown shows it.
const char* label_printer_type_name(const std::string& key);

/// The choices for the stored settings.
LabelPrinterChoices label_printer_choices();

/// A stored type this device no longer offers (Bluetooth on a device without it) becomes
/// network and is saved, so the page, Web Setup and printing all use the same printer.
void normalize_label_printer_type();

/// The choices for these settings: what the page would offer once they are stored.
LabelPrinterChoices label_printer_choices(const std::string& type, const std::string& protocol,
                                          const std::string& bt_name, int size, int preset,
                                          int label_count);

/// The page's rows. Each stores through LabelPrinterSettingsManager and returns false,
/// storing nothing, for a value the page does not offer.
bool apply_label_printer_type(const std::string& type);       ///< resets protocol and size
bool apply_label_printer_address(const std::string& address); ///< empty clears it
bool apply_label_printer_port(int port);
bool apply_label_size(int index); ///< a size too small for text sets QR Only
bool apply_label_preset(int preset);
bool apply_label_count(int count);

/**
 * @brief The page's dropdown lists, selections and flags, as subjects its rows bind:
 * `lp_type_options`/`lp_type_selected`, `lp_size_options`/`lp_size_selected`/
 * `lp_size_disabled` (the printer detects its size), `lp_preset_options`/
 * `lp_preset_selected`/`lp_preset_disabled` (QR Only forced), `lp_count_options`/
 * `lp_count_selected`, and `lp_address_invalid` (a stored address the check refuses).
 * Created on first use and kept for the process; every apply_* above publishes after it
 * stores, so the page follows a change made anywhere.
 */
void publish_label_printer_choices();

class LabelPrinterSettingsOverlay : public OverlayBase {
    friend class LabelPrinterSettingsOverlayTestAccess;

  public:
    ~LabelPrinterSettingsOverlay() override;

    // OverlayBase interface
    void init_subjects() override;
    void register_callbacks() override;
    const char* get_name() const override {
        return "Label Printer";
    }
    const char* xml_component() const override {
        return "label_printer_settings";
    }
    bool destroy_on_close() const override {
        return true;
    }
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

    bool is_created() const {
        return overlay_root_ != nullptr;
    }

    /// Shows the stored settings: a change made elsewhere (Web Setup) reaches the open page.
    void refresh();

    // Event handlers (called by the XML callback lambdas)
    void handle_address_changed();
    void handle_port_changed();
    void handle_label_size_changed(int index);
    void handle_preset_changed(int index);
    void handle_test_print();
    void handle_printer_selected(int index);
    void handle_type_changed(int index);
    void handle_usb_printer_selected(int index);
    void handle_bt_printer_selected(int index);
    void handle_bt_scan();
    void handle_bt_connect();
    void handle_bt_forget();
    void handle_label_count_changed(int index);
    void handle_user_printer_selected(int index);
    void handle_manual_entry_started();

  private:
    /// A discovered network printer with auto-detected protocol
    struct DiscoveredNetworkPrinter {
        DiscoveredPrinter printer;
        std::string protocol; ///< "raw" or "ipp"
        int score;
    };

    void init_address_input();
    void init_port_input();
    void init_discovery_dropdown();
    void init_usb_printer_dropdown();
    void init_bt_printer_dropdown();
    void start_label_printer_discovery();
    void stop_label_printer_discovery();
    void start_usb_detection();
    void stop_usb_detection();
    void start_bt_discovery();
    void stop_bt_discovery();
    void merge_and_update_discovery();
    void on_usb_printers_detected(const std::vector<helix::UsbPrinterInfo>& printers);
    void update_ipp_selected_subject();

    /// The saved network printer was chosen by discovery, not the user, so a
    /// better-ranked printer found later replaces it.
    bool auto_picked_ = false;

    // mDNS discovery (raw TCP + IPP, merged into single list)
    std::unique_ptr<IMdnsDiscovery> mdns_discovery_;     ///< _pdl-datastream._tcp
    std::unique_ptr<IMdnsDiscovery> ipp_mdns_discovery_; ///< _ipp._tcp
    std::vector<DiscoveredPrinter> raw_printers_;        ///< temp buffer for raw TCP results
    std::vector<DiscoveredPrinter> ipp_printers_;        ///< temp buffer for IPP results
    std::vector<DiscoveredNetworkPrinter> discovered_network_printers_; ///< merged list
    SubjectManager subjects_;               // declared ahead: tears down after the subjects it owns
    helix::Subject ipp_selected_subject_{}; ///< 0=not IPP, 1=IPP protocol selected

    // USB printer detection
    std::unique_ptr<helix::UsbPrinterDetector> usb_detector_;
    std::vector<helix::UsbPrinterInfo> detected_usb_printers_;

    // Bluetooth discovery
    /// Info about a discovered BT printer (UI thread copies)
    struct BtDeviceInfo {
        std::string mac;
        std::string name;
        bool paired = false;
        bool connected = false;
        bool is_ble = false;
        bool is_scanner = false; ///< HID barcode scanner — exclude from printer dropdown
    };

    std::shared_ptr<helix::bluetooth::SharedContext> bt_ctx_ =
        std::make_shared<helix::bluetooth::SharedContext>();
    helix::bluetooth::DiscoveryRun bt_discovery_;
    std::vector<BtDeviceInfo> bt_devices_;
    bool bt_discovering_ = false;
    /// Fills the Bluetooth dropdown from bt_devices_ and selects the stored address, which is
    /// the only one marked "(Saved)".
    void set_bt_device_options(lv_obj_t* dropdown);
    helix::Subject bt_scanning_subject_{};   ///< 0=idle, 1=scanning
    helix::Subject test_printing_subject_{}; ///< 0=idle, 1=printing

    /// Publishes the page's choices and its IPP flag.
    void publish_choices();

  public:
    void test_printing_subject_set(int val) {
        lv_subject_set_int(&test_printing_subject_, val);
    }
};

inline LabelPrinterSettingsOverlay& get_label_printer_settings_overlay() {
    return lazy_global<LabelPrinterSettingsOverlay>("LabelPrinterSettingsOverlay");
}

} // namespace helix::settings
