// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file ui_bt_device_list.h
 * @brief The Bluetooth device list behind a settings screen, and the pair and forget flows.
 *
 * Label Printer and Barcode Scanner settings list saved and discovered devices in a dropdown,
 * scan for more, pair and forget. This holds what they share; each screen decides what its
 * list contains, how an entry reads and what pairing or forgetting stores.
 */

#include "bt_discovery_run.h"
#include "lvgl/lvgl.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace helix::bluetooth {

/// A device in a settings screen's list.
struct ListedDevice : DiscoveredDevice {
    bool connected = false;
};

/// The devices a screen lists, in dropdown order, and the scan that adds to them. UI thread only.
class DeviceList {
  public:
    std::vector<ListedDevice> devices;

    /// The entry with this address, or nullptr.
    ListedDevice* find(const std::string& mac);
    /// The entry a dropdown index names, or nullptr.
    const ListedDevice* at(int index) const;
    /// Appends a discovered device unless its address is listed already.
    bool add(const DiscoveredDevice& found);
    void remove(const std::string& mac);

    /// Fills @p dropdown with one @p label per device and selects @p selected_mac, or the
    /// first entry when it is not listed.
    void show(lv_obj_t* dropdown, const std::string& selected_mac,
              const std::function<std::string(const ListedDevice&)>& label) const;

    bool scanning() const {
        return scanning_;
    }
    /// Marks a scan as running: sets @p indicator to 1 and drops unpaired entries other than
    /// @p keep_mac. False, changing nothing, without discovery or with a scan already running.
    /// Follow with run_scan() once the screen shows the pruned list.
    bool begin_scan(lv_subject_t* indicator, const std::string& keep_mac = {});
    /// Runs the scan begin_scan() marked. The indicator is cleared before
    /// @p callbacks.on_finished; a scan that cannot run is reported with a toast.
    void run_scan(std::shared_ptr<SharedContext> ctx, LifetimeToken token,
                  DiscoveryRun::Callbacks callbacks);
    void stop_scan();

  private:
    void end_scan();

    DiscoveryRun discovery_;
    lv_subject_t* indicator_ = nullptr;
    bool scanning_ = false;
};

/// Asks "Pair with <name>?" under @p title. On Pair, shows "Pairing..." and calls @p on_pair,
/// or reports that Bluetooth is not available. @p owner gates the confirm.
void confirm_pair(const char* title, const std::string& name, LifetimeToken owner,
                  std::function<void()> on_pair);

/// Pairs @p mac on a worker thread and calls @p on_worker there with pair()'s result and,
/// when negative, the error text. The callback defers its own UI work. False, with the
/// failure reported, when no thread could be spawned.
bool pair_on_worker(
    std::shared_ptr<SharedContext> ctx, const std::string& mac,
    std::function<void(helix_bt_context*, int ret, const std::string& error)> on_worker);

/// Unpairs @p mac on a worker thread, then on the UI thread, while @p token is alive, calls
/// @p clear to drop it from settings and the list. @p clear runs even when BlueZ refuses,
/// and the toast is @p forgotten_message only when it did not.
void forget_device(const std::string& mac, LifetimeToken token, std::string forgotten_message,
                   std::function<void()> clear);

} // namespace helix::bluetooth
