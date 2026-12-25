// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_bt_device_list.h"

#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "bluetooth_loader.h"
#include "core/log_redact.h"
#include "helix_thread.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <system_error>
#include <thread>

namespace helix::bluetooth {

ListedDevice* DeviceList::find(const std::string& mac) {
    for (auto& d : devices) {
        if (d.mac == mac)
            return &d;
    }
    return nullptr;
}

const ListedDevice* DeviceList::at(int index) const {
    if (index < 0 || index >= static_cast<int>(devices.size()))
        return nullptr;
    return &devices[static_cast<size_t>(index)];
}

bool DeviceList::add(const DiscoveredDevice& found) {
    if (find(found.mac))
        return false;
    devices.push_back({found});
    return true;
}

void DeviceList::remove(const std::string& mac) {
    devices.erase(std::remove_if(devices.begin(), devices.end(),
                                 [&mac](const ListedDevice& d) { return d.mac == mac; }),
                  devices.end());
}

void DeviceList::show(lv_obj_t* dropdown, const std::string& selected_mac,
                      const std::function<std::string(const ListedDevice&)>& label) const {
    std::string options;
    uint32_t selected = 0;
    for (size_t i = 0; i < devices.size(); ++i) {
        if (!options.empty())
            options += "\n";
        options += label(devices[i]);
        if (!devices[i].mac.empty() && devices[i].mac == selected_mac)
            selected = static_cast<uint32_t>(i);
    }
    lv_dropdown_set_options(dropdown, options.c_str());
    // New options select the first entry, which the closed dropdown would name.
    lv_dropdown_set_selected(dropdown, selected);
}

bool DeviceList::begin_scan(lv_subject_t* indicator, const std::string& keep_mac) {
    auto& loader = BluetoothLoader::instance();
    if (!loader.is_available() || !loader.discover) {
        spdlog::warn("[Bluetooth] Discovery unavailable");
        return false;
    }
    if (scanning_) {
        spdlog::debug("[Bluetooth] Discovery already in progress");
        return false;
    }
    scanning_ = true;
    devices.erase(std::remove_if(devices.begin(), devices.end(),
                                 [&keep_mac](const ListedDevice& d) {
                                     return !d.paired && d.mac != keep_mac;
                                 }),
                  devices.end());
    indicator_ = indicator;
    lv_subject_set_int(indicator_, 1);
    return true;
}

void DeviceList::end_scan() {
    scanning_ = false;
    if (indicator_)
        lv_subject_set_int(indicator_, 0);
}

void DeviceList::run_scan(std::shared_ptr<SharedContext> ctx, LifetimeToken token,
                          DiscoveryRun::Callbacks callbacks) {
    const auto report_failure = [] {
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      lv_tr("Could not start Bluetooth discovery"), 3000);
    };
    callbacks.on_finished = [this, report_failure,
                             finished = std::move(callbacks.on_finished)](bool ok) {
        if (!ok)
            report_failure();
        end_scan();
        if (finished)
            finished(ok);
    };

    if (!discovery_.start(std::move(ctx), 15000, std::move(token), std::move(callbacks))) {
        end_scan();
        report_failure();
        return;
    }
    spdlog::info("[Bluetooth] Started discovery");
}

void DeviceList::stop_scan() {
    if (!scanning_)
        return;
    discovery_.cancel();
    end_scan();
    spdlog::debug("[Bluetooth] Stopped discovery");
}

void confirm_pair(const char* title, const std::string& name, LifetimeToken owner,
                  std::function<void()> on_pair) {
    auto msg = fmt::format("{} {}?", lv_tr("Pair with"), name);
    // The device rides in the capture, so a dismissal leaks nothing (#1380).
    helix::ui::ConfirmOptions opts;
    opts.owner_token = std::move(owner);
    auto* dialog = helix::ui::modal_confirm(
        title, msg.c_str(), ModalSeverity::Info, lv_tr("Pair"),
        [on_pair = std::move(on_pair)] {
            auto& loader = BluetoothLoader::instance();
            if (!loader.is_available() || !loader.pair) {
                ToastManager::instance().show(ToastSeverity::ERROR,
                                              lv_tr("Bluetooth not available"));
                return;
            }
            ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Pairing..."), 5000);
            on_pair();
        },
        opts);
    if (!dialog) {
        spdlog::warn("[Bluetooth] Failed to show pairing confirmation");
    }
}

bool pair_on_worker(
    std::shared_ptr<SharedContext> ctx, const std::string& mac,
    std::function<void(helix_bt_context*, int ret, const std::string& error)> on_worker) {
    // Thread spawn can fail, so it sits in try/catch (#724, #837, [L083]).
    try {
        helix::make_thread([ctx = std::move(ctx), mac, on_worker = std::move(on_worker)]() {
            auto& loader = BluetoothLoader::instance();
            auto* bt = ctx->get();
            const int ret = bt ? loader.pair(bt, mac.c_str()) : -ENODEV;
            std::string error;
            if (ret < 0)
                error =
                    bt && loader.last_error ? loader.last_error(bt) : "Bluetooth not initialized";
            on_worker(bt, ret, error);
        }).detach();
    } catch (const std::system_error& e) {
        spdlog::error("[Bluetooth] Failed to spawn pair thread: {}", e.what());
        ToastManager::instance().hide(); // the "Pairing..." toast
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Pairing failed"), 3000);
        return false;
    }
    return true;
}

void forget_device(const std::string& mac, LifetimeToken token, std::string forgotten_message,
                   std::function<void()> clear) {
    // Thread creation can fail on AD5M/CC1 due to tight thread limits, so the
    // spawn sits in try/catch (#724).
    try {
        helix::make_thread([mac, token, forgotten_message = std::move(forgotten_message),
                            clear = std::move(clear)]() mutable {
            bool unpaired = false;
            auto& loader = BluetoothLoader::instance();
            if (!loader.is_available() || !loader.remove_device) {
                spdlog::error("[Bluetooth] remove_device symbol missing");
            } else if (auto* ctx = loader.get_or_create_context(); !ctx) {
                spdlog::error("[Bluetooth] Failed to get BT context for remove_device");
            } else if (int r = loader.remove_device(ctx, mac.c_str()); r < 0) {
                spdlog::error("[Bluetooth] remove_device failed for {}: r={} err={}",
                              helix::redact::mac(mac), r,
                              loader.last_error ? loader.last_error(ctx) : "unknown");
            } else {
                spdlog::info("[Bluetooth] BlueZ unpair succeeded for {}", helix::redact::mac(mac));
                unpaired = true;
            }

            token.defer("bluetooth::forget_device", [unpaired,
                                                     message = std::move(forgotten_message),
                                                     clear = std::move(clear)] {
                clear();
                if (unpaired) {
                    ToastManager::instance().show(ToastSeverity::SUCCESS, message.c_str(), 2000);
                } else {
                    // The bond is still on the system.
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr(
                            "Cleared from settings — system unpair failed, may need OS Bluetooth"),
                        5000);
                }
            });
        }).detach();
    } catch (const std::system_error& e) {
        spdlog::error("[Bluetooth] Failed to spawn forget thread: {}", e.what());
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Could not forget device"), 3000);
    }
}

} // namespace helix::bluetooth
