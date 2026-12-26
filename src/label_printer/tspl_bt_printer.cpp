// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_LABEL_PRINTER

#include "tspl_bt_printer.h"

#include "bluetooth_loader.h"
#include "bt_print_utils.h"
#include "core/log_redact.h"
#include "core/update_queue.h"
#include "helix_thread.h"
#include "lvgl.h"
#include "phomemo_printer.h"
#include "tspl_protocol.h"

#include <spdlog/spdlog.h>

#include <thread>

namespace helix::label {

void TsplBluetoothPrinter::set_device(const std::string& mac, int channel) {
    mac_ = mac;
    channel_ = channel;
}

std::string TsplBluetoothPrinter::name() const {
    return "TSPL (Bluetooth)";
}

std::vector<LabelSize> TsplBluetoothPrinter::supported_sizes() const {
    // The PM240 takes the same rolls at the same 203 DPI.
    return helix::PhomemoPrinter::supported_sizes_static();
}

void TsplBluetoothPrinter::print(const LabelBitmap& bitmap, const LabelSize& size,
                                 PrintCallback callback) {
    auto& loader = helix::bluetooth::BluetoothLoader::instance();
    if (!loader.is_available()) {
        spdlog::error("TSPL BT: Bluetooth not available");
        helix::ui::queue_update("TsplBluetoothPrinter::print", [callback]() {
            if (callback)
                callback(false, lv_tr("Bluetooth not available"));
        });
        return;
    }

    if (mac_.empty()) {
        spdlog::error("TSPL BT: No device configured");
        helix::ui::queue_update("TsplBluetoothPrinter::print", [callback]() {
            if (callback)
                callback(false, lv_tr("Bluetooth device not configured"));
        });
        return;
    }

    auto commands = tspl_build_job(bitmap, size);
    spdlog::warn("TSPL BT: sending {} bytes to {} ch{}", commands.size(), helix::redact::mac(mac_),
                 channel_);

    std::string mac = mac_;
    int channel = channel_;

    // Wrap thread spawn in try/catch — pthread_create EAGAIN on resource-constrained
    // ARM (AD5M/CC1) throws std::system_error which aborts with std::terminate
    // if it escapes an LVGL event frame (#724, #837, [L083]).
    try {
        helix::make_thread([mac, channel, commands = std::move(commands), callback]() {
            auto result = helix::bluetooth::rfcomm_send(mac, channel, commands, "TSPL BT");

            helix::ui::queue_update("TsplBluetoothPrinter::print", [callback, result]() {
                if (callback)
                    callback(result.success, result.error);
            });
        }).detach();
    } catch (const std::system_error& e) {
        spdlog::error("TSPL BT: failed to spawn print thread: {}", e.what());
        helix::ui::queue_update("TsplBluetoothPrinter::print", [callback]() {
            if (callback)
                callback(false, lv_tr("System busy — please try again"));
        });
    }
}

} // namespace helix::label

#endif // HELIX_HAS_LABEL_PRINTER
