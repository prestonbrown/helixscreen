// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_barcode_scanner.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_row_text.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "bluetooth_loader.h"
#include "config.h"
#include "core/log_redact.h"
#include "core/update_queue.h"
#include "helix_thread.h"
#include "input_device_scanner.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "ui/ui_widget_helpers.h"
#include "usb_scanner_monitor.h"
#include "webcam_selection.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <thread>

namespace helix::ui {

// CONSTRUCTOR / DESTRUCTOR

BarcodeScannerSettingsOverlay::~BarcodeScannerSettingsOverlay() {
    stop_bt_discovery();
}

// INITIALIZATION

void BarcodeScannerSettingsOverlay::init_subjects() {
    auto& loader = helix::bluetooth::BluetoothLoader::instance();
    UI_MANAGED_SUBJECT_INT(bt_available_subject_, loader.is_available() ? 1 : 0,
                           "scanner_bt_available", subjects_);

    UI_MANAGED_SUBJECT_INT(bt_discovering_subject_, 0, "scanner_bt_discovering", subjects_);

    UI_MANAGED_SUBJECT_INT(keymap_index_subject_, scanner_keymap_index(), "scanner_keymap_index",
                           subjects_);

    UI_MANAGED_SUBJECT_STRING(current_device_label_subject_, current_device_label_buf_, "",
                              "scanner_current_device_label", subjects_);

    UI_MANAGED_SUBJECT_STRING_N(scan_camera_options_subject_, scan_camera_options_buf_.initial(),
                                scan_camera_options_buf_.capacity(), "", "scanner_camera_options",
                                subjects_);
    UI_MANAGED_SUBJECT_INT(scan_camera_selected_subject_, 0, "scanner_camera_selected", subjects_);
    publish_scan_camera_choices();

    // Cameras that arrive after the page opened, or go away, reshape the list.
    if (lv_subject_t* list = lv_xml_get_subject(nullptr, "webcam_list_generation")) {
        webcam_list_observer_ = helix::ui::observe<int>(
            list, this,
            [](BarcodeScannerSettingsOverlay* self, int) { self->publish_scan_camera_choices(); },
            get_printer_state().get_subjects_lifetime());
    }
}

void BarcodeScannerSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_bs_scan_bluetooth",
         [](lv_event_t* e) {
             auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e);
             if (!self)
                 return;
             if (self->bt_discovering_)
                 self->stop_bt_discovery();
             else
                 self->start_bt_discovery();
         }},
        {"on_bs_refresh_usb",
         [](lv_event_t* e) {
             if (auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e))
                 self->populate_device_list();
         }},
        {"on_bs_keymap_changed",
         [](lv_event_t* e) {
             if (auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e))
                 self->handle_keymap_changed(event_selected(e));
         }},
        {"on_bs_scan_camera_changed",
         [](lv_event_t* e) {
             if (auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e))
                 self->handle_scan_camera_changed(event_selected(e));
         }},
        {"on_bs_row_clicked",
         [](lv_event_t* e) {
             auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e);
             if (!self)
                 return;
             const DeviceRow* found = self->device_row_from_event(e);
             if (!found)
                 return;
             // Copied: selecting repopulates the list, which drops the row.
             const DeviceRow row = *found;
             self->handle_device_selected(row.vendor_product, row.device_name, row.bt_mac);
         }},
        {"on_bs_row_forget",
         [](lv_event_t* e) {
             auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e);
             if (!self)
                 return;
             const DeviceRow* row = self->device_row_from_event(e);
             if (!row || row->bt_mac.empty())
                 return;
             const std::string mac = row->bt_mac;
             self->handle_bt_forget(mac);
         }},
        {"on_bs_bt_scanner_selected",
         [](lv_event_t* e) {
             auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e);
             if (!self)
                 return;
             self->update_bt_action_buttons();

             // Persist the selection if the chosen device is already paired — that's
             // the user's "use this scanner" choice. Unpaired entries are skipped here;
             // they get persisted in the post-pair callback instead.
             const int idx = self->selected_bt_index();
             if (idx < 0 || idx >= static_cast<int>(self->bt_devices_.size()))
                 return;
             const auto& dev = self->bt_devices_[idx];
             if (!dev.paired || dev.mac.empty())
                 return;
             auto& s = helix::SettingsManager::instance();
             if (s.get_scanner_bt_address() == dev.mac)
                 return;
             spdlog::info("[BarcodeScannerSettings] Active BT scanner -> {} ({})", dev.name,
                          helix::redact::mac(dev.mac));
             s.set_scanner_device_id(""); // BT path supersedes USB VID:PID match
             s.set_scanner_device_name(dev.name);
             s.set_scanner_bt_address(dev.mac);
             self->refresh_current_selection_label();
         }},
        {"on_bs_bt_pair",
         [](lv_event_t* e) {
             auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e);
             if (!self)
                 return;
             const int idx = self->selected_bt_index();
             if (idx < 0)
                 return;
             const auto& dev = self->bt_devices_[idx];
             if (dev.paired)
                 return; // already paired; button should be disabled
             self->pair_bt_device(dev.mac, dev.name);
         }},
        {"on_bs_bt_forget",
         [](lv_event_t* e) {
             auto* self = OverlayBase::from_event<BarcodeScannerSettingsOverlay>(e);
             if (!self)
                 return;
             const int idx = self->selected_bt_index();
             if (idx < 0)
                 return;
             const auto& dev = self->bt_devices_[idx];
             if (dev.mac.empty())
                 return;
             self->handle_bt_forget(dev.mac);
         }},
    });
}

// LIFECYCLE

void BarcodeScannerSettingsOverlay::on_activate() {
    OverlayBase::on_activate();

    usb_list_ = find_required(overlay_root_, "usb_device_list", get_name());

    publish_scan_camera_choices();

    if (auto* row = find_required(overlay_root_, "row_bt_scanners", get_name()))
        bt_dropdown_ = helix::ui::find_required(row, "dropdown", get_name());
    btn_bt_pair_ = find_required(overlay_root_, "btn_bt_pair", get_name());
    btn_bt_forget_ = find_required(overlay_root_, "btn_bt_forget", get_name());

    bt_devices_.clear();
    // The saved scanner shows at once, even with the plugin unavailable;
    // seed_known_bt_devices() later merges in what BlueZ knows.
    const auto saved_mac = helix::SettingsManager::instance().get_scanner_bt_address();
    const auto saved_name = helix::SettingsManager::instance().get_scanner_device_name();
    if (!saved_mac.empty()) {
        BtDeviceInfo saved;
        saved.mac = saved_mac;
        saved.name = saved_name.empty() ? saved_mac : saved_name;
        saved.paired = true;
        bt_devices_.push_back(saved);
    }

    refresh_current_selection_label();
    populate_device_list();
    populate_bt_dropdown();
    seed_known_bt_devices();
}

void BarcodeScannerSettingsOverlay::seed_known_bt_devices() {
    auto& loader = helix::bluetooth::BluetoothLoader::instance();
    if (!loader.is_available() || !loader.enumerate_known)
        return;

    // init() and enumerate_known() are D-Bus round trips that can each take the full
    // method timeout, so they run on a worker (THREADING.md section 8).
    auto shared_ctx = bt_ctx_;
    auto tok = lifetime_.token();
    try {
        helix::make_thread([this, shared_ctx, tok]() {
            std::vector<BtDeviceInfo> known;
            auto& ldr = helix::bluetooth::BluetoothLoader::instance();
            if (auto* ctx = shared_ctx->get()) {
                ldr.enumerate_known(
                    ctx,
                    [](const helix_bt_device* dev, void* ud) {
                        if (!dev || !dev->is_scanner)
                            return;
                        BtDeviceInfo info;
                        info.mac = dev->mac ? dev->mac : "";
                        info.name = dev->name ? dev->name : "Unknown";
                        info.paired = dev->paired;
                        info.is_ble = dev->is_ble;
                        static_cast<std::vector<BtDeviceInfo>*>(ud)->push_back(info);
                    },
                    &known);
            }
            tok.defer("BarcodeScannerSettingsOverlay::seed_known_bt_devices",
                      [this, known = std::move(known)]() {
                          // BlueZ's entry replaces one seeded from settings or a scan.
                          for (const auto& info : known) {
                              auto it = std::find_if(
                                  bt_devices_.begin(), bt_devices_.end(),
                                  [&](const BtDeviceInfo& d) { return d.mac == info.mac; });
                              if (it != bt_devices_.end())
                                  *it = info;
                              else
                                  bt_devices_.push_back(info);
                          }
                          populate_device_list();
                          populate_bt_dropdown();
                      });
        }).detach();
    } catch (const std::system_error& e) {
        spdlog::warn("[{}] Failed to spawn known-device thread: {}", get_name(), e.what());
    }
}

void BarcodeScannerSettingsOverlay::on_deactivating(DeactivateReason) {
    stop_bt_discovery();
    usb_list_ = nullptr;
    bt_dropdown_ = nullptr;
    btn_bt_pair_ = nullptr;
    btn_bt_forget_ = nullptr;
}

// INTERNAL HELPERS

void BarcodeScannerSettingsOverlay::refresh_current_selection_label() {
    auto id = helix::SettingsManager::instance().get_scanner_device_id();
    auto name = helix::SettingsManager::instance().get_scanner_device_name();
    const char* text = id.empty() ? lv_tr("Auto-detect") : name.c_str();
    lv_subject_set_string(&current_device_label_subject_, text);
}

// DEVICE LIST POPULATION

void BarcodeScannerSettingsOverlay::add_device_row(lv_obj_t* container, const char* icon,
                                                   const std::string& label,
                                                   const std::string& sublabel, bool selected,
                                                   DeviceRow row) {
    if (!container)
        return;

    const std::string index = std::to_string(device_rows_.size());
    const char* attrs[] = {
        "row_icon",    icon,
        "hide_check",  selected ? "false" : "true",
        "hide_forget", row.bt_mac.empty() ? "true" : "false",
        "index",       index.c_str(),
        nullptr,
    };
    lv_obj_t* obj =
        static_cast<lv_obj_t*>(lv_xml_create(container, "barcode_scanner_device_row", attrs));
    if (!obj)
        return;
    // Device names come from the hardware.
    helix::ui::set_row_label_text(obj, "row_label", label.c_str());
    helix::ui::set_row_label_text(obj, "row_sublabel", sublabel.c_str());
    device_rows_.push_back(std::move(row));
}

const BarcodeScannerSettingsOverlay::DeviceRow*
BarcodeScannerSettingsOverlay::device_row_from_event(lv_event_t* e) const {
    const auto index = helix::ui::event_user_int(e);
    if (!index || *index < 0 || static_cast<size_t>(*index) >= device_rows_.size())
        return nullptr;
    return &device_rows_[static_cast<size_t>(*index)];
}

void BarcodeScannerSettingsOverlay::populate_device_list() {
    if (usb_list_)
        helix::ui::safe_clean_children(usb_list_);
    device_rows_.clear();
    if (!usb_list_)
        return;

    // Auto-detect always first
    auto& settings = helix::SettingsManager::instance();
    const bool auto_selected =
        settings.get_scanner_device_id().empty() && settings.get_scanner_bt_address().empty();
    add_device_row(usb_list_, "magnify", lv_tr("Auto-detect"), lv_tr("Use first HID scanner found"),
                   auto_selected, DeviceRow{std::string{}, "Auto-detect", std::string{}});

    auto devices = helix::input::enumerate_usb_hid_devices();
    spdlog::debug("[{}] Enumerated {} HID devices", get_name(), devices.size());

    int usb_count = 0;
    for (const auto& dev : devices) {
        if (dev.bus_type == 0x05)
            continue; // BT HIDs handled via dropdown
        const std::string vendor_product = dev.vendor_id + ":" + dev.product_id;
        const std::string sublabel = vendor_product + "  " + dev.event_path;
        const bool selected = vendor_product == settings.get_scanner_device_id();
        add_device_row(usb_list_, "usb", dev.name, sublabel, selected,
                       DeviceRow{vendor_product, dev.name, std::string{}});
        usb_count++;
    }
}

int BarcodeScannerSettingsOverlay::selected_bt_index() const {
    if (!bt_dropdown_)
        return -1;
    if (bt_devices_.empty())
        return -1;
    const uint32_t sel = lv_dropdown_get_selected(bt_dropdown_);
    if (sel >= bt_devices_.size())
        return -1;
    return static_cast<int>(sel);
}

void BarcodeScannerSettingsOverlay::populate_bt_dropdown() {
    if (!bt_dropdown_)
        return;

    const auto saved_mac = helix::SettingsManager::instance().get_scanner_bt_address();

    if (bt_devices_.empty()) {
        lv_dropdown_set_options(bt_dropdown_, "(none)");
        lv_dropdown_set_selected(bt_dropdown_, 0);
        update_bt_action_buttons();
        return;
    }

    std::string options;
    int selected_idx = 0;
    for (size_t i = 0; i < bt_devices_.size(); ++i) {
        const auto& d = bt_devices_[i];
        if (!options.empty())
            options += "\n";
        options += d.name;
        if (d.paired)
            options += " (paired)";
        if (!d.mac.empty() && d.mac == saved_mac)
            selected_idx = static_cast<int>(i);
    }
    lv_dropdown_set_options(bt_dropdown_, options.c_str());
    lv_dropdown_set_selected(bt_dropdown_, selected_idx);
    update_bt_action_buttons();
}

void BarcodeScannerSettingsOverlay::update_bt_action_buttons() {
    const int idx = selected_bt_index();
    const bool has_sel = (idx >= 0);
    const bool paired = has_sel && bt_devices_[idx].paired;

    if (btn_bt_pair_) {
        if (has_sel && !paired)
            lv_obj_remove_state(btn_bt_pair_, LV_STATE_DISABLED);
        else
            lv_obj_add_state(btn_bt_pair_, LV_STATE_DISABLED);
    }
    if (btn_bt_forget_) {
        if (has_sel && paired)
            lv_obj_remove_state(btn_bt_forget_, LV_STATE_DISABLED);
        else
            lv_obj_add_state(btn_bt_forget_, LV_STATE_DISABLED);
    }
}

void BarcodeScannerSettingsOverlay::handle_device_selected(const std::string& vendor_product,
                                                           const std::string& device_name,
                                                           const std::string& bt_mac) {
    auto& s = helix::SettingsManager::instance();

    spdlog::info("[{}] Selected: '{}' ({}{})", get_name(), device_name,
                 vendor_product.empty() ? "auto-detect" : vendor_product,
                 bt_mac.empty() ? "" : " bt:" + helix::redact::mac(bt_mac));

    s.set_scanner_device_id(vendor_product);
    s.set_scanner_device_name(vendor_product.empty() && bt_mac.empty() ? std::string{}
                                                                       : device_name);
    s.set_scanner_bt_address(bt_mac);

    refresh_current_selection_label();
    populate_device_list(); // redraw so checkmark moves to new selection
}

int scanner_keymap_index() {
    const std::string km = helix::SettingsManager::instance().get_scanner_keymap();
    for (size_t i = 0; i < std::size(kScannerKeymaps); ++i) {
        if (km == kScannerKeymaps[i]) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

bool apply_scanner_keymap(int index) {
    if (index < 0 || index >= static_cast<int>(std::size(kScannerKeymaps))) {
        return false;
    }
    store_scanner_keymap(kScannerKeymaps[index]);
    return true;
}

std::string stored_scanner_keymap() {
    return Config::get_instance()->get<std::string>("/scanner/keymap", "qwerty");
}

void store_scanner_keymap(const std::string& keymap) {
    const bool listed = std::any_of(std::begin(kScannerKeymaps), std::end(kScannerKeymaps),
                                    [&keymap](const char* k) { return keymap == k; });
    // The scanner reads an unlisted layout as US, as it does at startup.
    const std::string used = listed ? keymap : std::string("qwerty");
    helix::SettingsManager::instance().set_scanner_keymap(used);
    helix::UsbScannerMonitor::set_active_layout(helix::UsbScannerMonitor::parse_keymap(used));
    if (!listed) {
        Config* config = Config::get_instance();
        config->set<std::string>("/scanner/keymap", keymap);
        config->save();
    }
}

void BarcodeScannerSettingsOverlay::refresh() {
    if (subjects_initialized_ &&
        lv_subject_get_int(&keymap_index_subject_) != scanner_keymap_index()) {
        lv_subject_set_int(&keymap_index_subject_, scanner_keymap_index());
    }
}

void BarcodeScannerSettingsOverlay::publish_scan_camera_choices() {
    const auto& cams = get_printer_state().capabilities_state().get_webcams();
    const std::string saved = helix::SettingsManager::instance().get_scanner_camera();

    std::string options = lv_tr("Auto");
    int selected = 0;
    scan_camera_names_.clear();
    for (const auto& choice : helix::webcam::camera_choices(cams)) {
        scan_camera_names_.push_back(choice.name);
        options += "\n" + choice.name;
        if (choice.name == saved)
            selected = static_cast<int>(scan_camera_names_.size());
    }
    // A saved camera Moonraker no longer lists reads as Auto, as the scan does.
    scan_camera_options_buf_.publish(scan_camera_options_subject_, options);
    helix::ui::publish_selected(scan_camera_selected_subject_, selected);
}

void BarcodeScannerSettingsOverlay::handle_scan_camera_changed(int dropdown_index) {
    const bool named =
        dropdown_index > 0 && static_cast<size_t>(dropdown_index) <= scan_camera_names_.size();
    helix::SettingsManager::instance().set_scanner_camera(
        named ? scan_camera_names_[static_cast<size_t>(dropdown_index) - 1] : std::string());
}

void BarcodeScannerSettingsOverlay::handle_keymap_changed(int dropdown_index) {
    apply_scanner_keymap(dropdown_index);
}

void BarcodeScannerSettingsOverlay::start_bt_discovery() {
    auto& loader = helix::bluetooth::BluetoothLoader::instance();
    if (!loader.is_available() || !loader.discover) {
        spdlog::warn("[{}] BT discovery unavailable", get_name());
        return;
    }

    if (bt_discovering_) {
        spdlog::debug("[{}] BT discovery already in progress", get_name());
        return;
    }

    bt_discovering_ = true;

    // Keep already-paired devices; remove unpaired (stale discovery results)
    bt_devices_.erase(std::remove_if(bt_devices_.begin(), bt_devices_.end(),
                                     [](const BtDeviceInfo& d) { return !d.paired; }),
                      bt_devices_.end());

    lv_subject_set_int(&bt_discovering_subject_, 1);

    // Refresh device list immediately so paired BT devices are visible
    // while discovery is in progress.
    populate_device_list();
    populate_bt_dropdown();

    helix::bluetooth::DiscoveryRun::Callbacks callbacks;
    callbacks.accept = [](const helix_bt_device& dev) { return dev.is_scanner; };
    callbacks.on_device = [this](const helix::bluetooth::DiscoveredDevice& found) {
        for (const auto& existing : bt_devices_) {
            if (existing.mac == found.mac)
                return;
        }
        BtDeviceInfo info;
        info.mac = found.mac;
        info.name = found.name;
        info.paired = found.paired;
        info.is_ble = found.is_ble;
        bt_devices_.push_back(info);
        spdlog::debug("[BarcodeScannerSettings] BT discovered: {} ({})", info.name,
                      helix::redact::mac(info.mac));
        populate_bt_dropdown();
    };
    callbacks.on_finished = [this](bool ok) {
        if (!ok)
            ToastManager::instance().show(ToastSeverity::ERROR,
                                          lv_tr("Could not start Bluetooth discovery"), 3000);
        bt_discovering_ = false;
        lv_subject_set_int(&bt_discovering_subject_, 0);
        spdlog::info("[BarcodeScannerSettings] BT discovery finished, {} scanner(s) found",
                     bt_devices_.size());
        populate_bt_dropdown();
    };

    if (!bt_discovery_.start(bt_ctx_, 15000, lifetime_.token(), std::move(callbacks))) {
        bt_discovering_ = false;
        lv_subject_set_int(&bt_discovering_subject_, 0);
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      lv_tr("Could not start Bluetooth discovery"), 3000);
        return;
    }

    spdlog::info("[{}] Started Bluetooth scanner discovery", get_name());
}

void BarcodeScannerSettingsOverlay::stop_bt_discovery() {
    if (!bt_discovering_)
        return;

    bt_discovery_.cancel();
    bt_discovering_ = false;
    lv_subject_set_int(&bt_discovering_subject_, 0);

    spdlog::debug("[{}] Stopped Bluetooth discovery", get_name());
}

void BarcodeScannerSettingsOverlay::pair_bt_device(const std::string& mac,
                                                   const std::string& name) {
    auto msg = fmt::format("{} {}?", lv_tr("Pair with"), name);
    // mac/name ride in the capture, so nothing on the heap needs freeing on dismissal.
    helix::ui::ConfirmOptions opts;
    opts.owner_token = lifetime_.token(); // gates the confirm on this overlay
    auto* dialog = helix::ui::modal_confirm(
        lv_tr("Pair Bluetooth Scanner"), msg.c_str(), ModalSeverity::Info, lv_tr("Pair"),
        [this, mac, name] {
            auto& loader = helix::bluetooth::BluetoothLoader::instance();
            if (!loader.is_available() || !loader.pair) {
                ToastManager::instance().show(ToastSeverity::ERROR,
                                              lv_tr("Bluetooth not available"));
            } else {
                ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Pairing..."), 5000);

                // The confirm is gated on lifetime_ (owner_token above), so this
                // overlay is live here; the thread's completion defers through the
                // same token and is dropped once the overlay deactivates.
                auto shared_ctx = bt_ctx_;
                auto token = lifetime_.token();

                // Thread spawn can fail, so it sits in try/catch (#724).
                try {
                    helix::make_thread([this, mac, name, shared_ctx, token]() {
                        auto& ldr = helix::bluetooth::BluetoothLoader::instance();
                        auto* bt_ctx = shared_ctx->get();
                        int ret = bt_ctx ? ldr.pair(bt_ctx, mac.c_str()) : -ENODEV;
                        std::string err;
                        if (ret < 0)
                            err = bt_ctx && ldr.last_error ? ldr.last_error(bt_ctx)
                                                           : "Bluetooth not initialized";
                        int paired_r = -1;
                        int bonded_r = -1;
                        // sd_bus_call_method returns any non-negative integer on success.
                        if (ret >= 0) {
                            paired_r = ldr.is_paired ? ldr.is_paired(bt_ctx, mac.c_str()) : -1;
                            bonded_r = ldr.is_bonded ? ldr.is_bonded(bt_ctx, mac.c_str()) : -1;
                            spdlog::info("[BarcodeScannerSettings] Post-pair: ret={} is_paired={} "
                                         "is_bonded={}",
                                         ret, paired_r, bonded_r);
                        }

                        // After BlueZ reports Pair success, the kernel still has to
                        // bring up the HID profile and create /dev/input/eventN.
                        // Always poll - even when Bonded=false, operators who set
                        // ClassicBondedOnly=false in /etc/bluetooth/input.conf can
                        // still get HID to attach, and we don't want to falsely
                        // report failure in that case. bonded_r is used below only
                        // to pick the right toast wording when HID does not appear.
                        bool hid_ok = false;
                        if (ret >= 0) {
                            for (int i = 0; i < 25; ++i) {
                                if (helix::input::find_bt_hid_device_by_mac(mac)) {
                                    hid_ok = true;
                                    break;
                                }
                                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                            }
                            spdlog::info("[BarcodeScannerSettings] Post-pair HID probe: hid_ok={}",
                                         hid_ok);
                        }

                        // Clean up broken pairing: if we paired but didn't bond,
                        // the device is stuck in a "paired" state that will cause
                        // AlreadyExists on the next attempt and still won't work.
                        // Remove it so the user gets a clean slate on retry.
                        if (ret >= 0 && !hid_ok && bonded_r != 1) {
                            spdlog::info("[BarcodeScannerSettings] Removing unbonded device {} "
                                         "to allow clean re-pair",
                                         helix::redact::mac(mac));
                            if (ldr.remove_device) {
                                ldr.remove_device(bt_ctx, mac.c_str());
                            }
                        }

                        token.defer("BarcodeScannerSettingsOverlay::pair_bt_device", [this, ret,
                                                                                      mac, name,
                                                                                      err, paired_r,
                                                                                      bonded_r,
                                                                                      hid_ok]() {
                            if (ret >= 0 && hid_ok) {
                                ToastManager::instance().show(ToastSeverity::SUCCESS,
                                                              lv_tr("Paired successfully"), 2000);
                            } else if (ret >= 0 && bonded_r != 1) {
                                // Paired but not bonded - Just-Works SSP left no
                                // persistent key, so BlueZ's input plugin will
                                // refuse HID. Almost always means the scanner
                                // wasn't in pairing mode when Pair ran.
                                spdlog::warn("[BarcodeScannerSettings] Paired but not bonded - "
                                             "scanner needs to be in pairing mode");
                                ToastManager::instance().show(
                                    ToastSeverity::WARNING,
                                    lv_tr("Pairing did not complete — the scanner did not bond. "
                                          "Try turning it off and on, then tap Pair again."),
                                    10000);
                            } else if (ret >= 0) {
                                // Bonded but HID profile still never came up.
                                // Rarer - device-specific firmware quirk or HID
                                // descriptor rejected by the kernel. Keep the
                                // technical escape hatch here for operators who
                                // can edit system config.
                                spdlog::warn("[BarcodeScannerSettings] Bonded but HID profile "
                                             "did not connect within 5s - scanner will not be "
                                             "usable");
                                ToastManager::instance().show(
                                    ToastSeverity::WARNING,
                                    lv_tr("Scanner bonded but didn't attach as a keyboard. Try "
                                          "turning the scanner off and on, then tap Pair again. "
                                          "If that fails, add ClassicBondedOnly=false to "
                                          "/etc/bluetooth/input.conf."),
                                    10000);
                            }

                            if (ret >= 0) {
                                for (auto& dev : bt_devices_) {
                                    if (dev.mac == mac) {
                                        dev.paired = (paired_r == 1);
                                        break;
                                    }
                                }

                                // Only adopt this scanner as the active one when
                                // the HID link actually came up. Persisting a
                                // broken bond means the app would keep "using" a
                                // scanner that can't send any input.
                                if (hid_ok) {
                                    helix::SettingsManager::instance().set_scanner_bt_address(mac);
                                    helix::SettingsManager::instance().set_scanner_device_name(
                                        name);
                                    refresh_current_selection_label();
                                }
                                populate_device_list();
                                populate_bt_dropdown();
                            } else {
                                spdlog::error("[BarcodeScannerSettings] Pairing failed: {}", err);
                                ToastManager::instance().show(ToastSeverity::ERROR,
                                                              lv_tr("Pairing failed"), 3000);
                            }
                        });
                    }).detach();
                } catch (const std::system_error& ex) {
                    spdlog::error("[BarcodeScannerSettings] Failed to spawn BT pair thread: {}",
                                  ex.what());
                    // Dismiss the "Pairing..." progress toast shown above so the user
                    // doesn't see a stale "in progress" message alongside the error.
                    ToastManager::instance().hide();
                    ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Pairing failed"),
                                                  3000);
                    // Re-sync Pair/Forget button enable state. Selection + paired
                    // flags are unchanged by the spawn failure, but call this so
                    // any ambient state (e.g. selection updated while the modal
                    // was open) is reflected - matches what the normal failure
                    // path achieves implicitly via populate_bt_dropdown().
                    update_bt_action_buttons();
                }
            }
        },
        opts);
    if (!dialog) {
        spdlog::warn("[{}] Failed to show pairing confirmation modal", get_name());
    }
}

void BarcodeScannerSettingsOverlay::handle_bt_forget(const std::string& mac) {
    spdlog::info("[{}] Forgetting BT scanner {}", get_name(), helix::redact::mac(mac));

    auto tok = lifetime_.token();
    // Thread spawn can fail, so it sits in try/catch (#724).
    // `this` is captured so the inner tok.defer lambda can access member state;
    // it is never dereferenced on the BG thread, and tok.defer silently drops
    // if the overlay has been destroyed (singleton lifetime + token guard).
    try {
        helix::make_thread([this, tok, mac]() {
            bool bluez_ok = false;
            auto& loader = helix::bluetooth::BluetoothLoader::instance();
            if (!loader.is_available() || !loader.remove_device) {
                spdlog::error("[BarcodeScannerSettings] remove_device symbol missing");
            } else {
                auto* ctx = loader.get_or_create_context();
                if (!ctx) {
                    spdlog::error(
                        "[BarcodeScannerSettings] Failed to get BT context for remove_device");
                } else {
                    int r = loader.remove_device(ctx, mac.c_str());
                    if (r < 0) {
                        const char* err = loader.last_error ? loader.last_error(ctx) : "unknown";
                        spdlog::error(
                            "[BarcodeScannerSettings] remove_device failed for {}: r={} err={}",
                            helix::redact::mac(mac), r, err);
                        // Fall through — clear settings so UI doesn't show a stale entry
                    } else {
                        spdlog::info("[BarcodeScannerSettings] BlueZ unpair succeeded for {}",
                                     helix::redact::mac(mac));
                        bluez_ok = true;
                    }
                }
            }

            tok.defer([this, mac, bluez_ok]() {
                auto& settings = helix::SettingsManager::instance();
                if (settings.get_scanner_bt_address() == mac) {
                    settings.set_scanner_bt_address("");
                    settings.set_scanner_device_id("");
                    settings.set_scanner_device_name("");
                }

                bt_devices_.erase(
                    std::remove_if(bt_devices_.begin(), bt_devices_.end(),
                                   [&mac](const BtDeviceInfo& d) { return d.mac == mac; }),
                    bt_devices_.end());

                refresh_current_selection_label();
                populate_device_list();
                populate_bt_dropdown();

                if (bluez_ok) {
                    ToastManager::instance().show(ToastSeverity::SUCCESS,
                                                  lv_tr("Bluetooth scanner forgotten"), 2000);
                } else {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr(
                            "Cleared from settings — system unpair failed, may need OS Bluetooth"),
                        5000);
                }
            });
        }).detach();
    } catch (const std::system_error& e) {
        spdlog::error("[{}] Failed to spawn forget thread: {}", get_name(), e.what());
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not forget device"), 3000);
    }
}

} // namespace helix::ui
