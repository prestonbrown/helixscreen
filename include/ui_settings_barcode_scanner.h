// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_dropdown_subjects.h"

#include "async_lifetime_guard.h"
#include "bt_discovery_run.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "input_device_scanner.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <memory>
#include <string>
#include <vector>

namespace helix::ui {

/// The keyboard layouts the scanner's Layout dropdown offers, in its order.
inline constexpr const char* kScannerKeymaps[] = {"qwerty", "qwertz", "azerty"};

/// The stored layout's index in kScannerKeymaps (0 for one it does not list).
int scanner_keymap_index();

/// What the Layout dropdown runs: stores the layout and makes it the scanner's. False,
/// storing nothing, for an index it does not offer.
bool apply_scanner_keymap(int index);

/// The layout as the settings file holds it, which the dropdown may not list.
std::string stored_scanner_keymap();

/// Stores @p keymap as written (a value the dropdown does not list included; the scanner
/// then reads US, as at startup): what a revert puts back.
void store_scanner_keymap(const std::string& keymap);

/// Persistent settings overlay for barcode scanner selection and configuration.
/// Twins LabelPrinterSettingsOverlay: keyboard-layout dropdown, USB device list,
/// Bluetooth discovery + pairing, Auto-detect option. Reached from the Spoolman
/// settings "Barcode Scanner" row.
class BarcodeScannerSettingsOverlay : public OverlayBase {
  public:
    ~BarcodeScannerSettingsOverlay() override;

    const char* get_name() const override {
        return "Barcode Scanner Settings";
    }
    const char* xml_component() const override {
        return "barcode_scanner_settings";
    }
    bool destroy_on_close() const override {
        return true;
    }
    HELIX_KIND_TAG(BarcodeScannerSettingsOverlay)

    void init_subjects() override;
    void register_callbacks() override;

    /// Shows the stored layout: a change made elsewhere (Web Setup) reaches the open page.
    void refresh();

  protected:
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

  private:
    void refresh_current_selection_label();
    void populate_device_list();
    /// What a device row selects. vendor_product is empty for auto-detect,
    /// bt_mac for a USB row.
    struct DeviceRow {
        std::string vendor_product;
        std::string device_name;
        std::string bt_mac;
    };
    /// One barcode_scanner_device_row; its index into device_rows_ is the
    /// click callbacks' event user_data.
    void add_device_row(lv_obj_t* container, const char* icon, const std::string& label,
                        const std::string& sublabel, bool selected, DeviceRow row);
    /// The row a row or Forget click came from, or nullptr.
    [[nodiscard]] const DeviceRow* device_row_from_event(lv_event_t* e) const;

    void handle_device_selected(const std::string& vendor_product, const std::string& device_name,
                                const std::string& bt_mac);
    void handle_keymap_changed(int dropdown_index);
    /// Publishes the camera dropdown's list and selection from the webcam list.
    void publish_scan_camera_choices();
    void handle_scan_camera_changed(int dropdown_index);

    // Bluetooth
    void start_bt_discovery();
    void stop_bt_discovery();
    void populate_bt_dropdown();
    /// Merges BlueZ's known scanners into bt_devices_ from a worker thread.
    void seed_known_bt_devices();
    void update_bt_action_buttons();
    void pair_bt_device(const std::string& mac, const std::string& name);
    void handle_bt_forget(const std::string& mac);
    int selected_bt_index() const;

    // Subjects (global scope — single-instance overlay)
    SubjectManager subjects_; // declared ahead: tears down after the subjects it owns
    helix::Subject bt_available_subject_{};
    helix::Subject bt_discovering_subject_{};
    helix::Subject keymap_index_subject_{};
    helix::Subject scan_camera_options_subject_{};
    helix::Subject scan_camera_selected_subject_{};
    helix::ui::SizedOptions scan_camera_options_buf_;
    ObserverGuard webcam_list_observer_;
    helix::Subject current_device_label_subject_{};
    char current_device_label_buf_[128]{};

    // Widget references (set in on_activate)
    lv_obj_t* usb_list_ = nullptr;
    std::vector<DeviceRow> device_rows_;         ///< One per row in usb_list_, in order
    std::vector<std::string> scan_camera_names_; ///< dropdown index - 1 -> webcam name; 0 is Auto
    lv_obj_t* bt_dropdown_ = nullptr;
    lv_obj_t* btn_bt_pair_ = nullptr;
    lv_obj_t* btn_bt_forget_ = nullptr;

    // BT state
    struct BtDeviceInfo {
        std::string mac;
        std::string name;
        std::string vendor_product;
        bool paired = false;
        bool is_ble = false;
    };

    std::shared_ptr<helix::bluetooth::SharedContext> bt_ctx_ =
        std::make_shared<helix::bluetooth::SharedContext>();
    helix::bluetooth::DiscoveryRun bt_discovery_;
    std::vector<BtDeviceInfo> bt_devices_;
    bool bt_discovering_ = false;
};

inline BarcodeScannerSettingsOverlay& get_barcode_scanner_settings_overlay() {
    return lazy_global<BarcodeScannerSettingsOverlay>("BarcodeScannerSettingsOverlay");
}

} // namespace helix::ui
