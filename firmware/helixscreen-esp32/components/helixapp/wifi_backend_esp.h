// SPDX-License-Identifier: GPL-3.0-or-later
//
// Task 13 — companion header for wifi_backend_esp.cpp. Firmware-local (not
// under include/): the one seam app_boot.cpp needs beyond the shared
// create_platform_wifi_backend() declaration in wifi_backend.h.

#pragma once

#include "esp_wifi_types.h"

#include <cstdint>
#include <string>

namespace helix {

// Gate flag for the esp_wifi hardware bring-up (esp_wifi_init/esp_wifi_start
// and their internal-DRAM allocations). Defaults to CLOSED: a WifiBackendEsp
// constructed and start_async()'d before this is opened (e.g. by
// NetworkWidget's ctor, which runs during build_shell() — well before
// app_boot.cpp's internal-DRAM boot gates clear) gets a harmless
// NOT_INITIALIZED WiFiError instead of running esp_wifi_init on the wrong
// thread/stack, preserving THE PATTERN (Task 8): the only >=32KB internal
// allocation on the net path happens on app_net_start()'s dedicated pthread,
// claimed AFTER the boot's internal-DRAM gates.
//
// app_boot.cpp's net thread calls this once, immediately before nudging the
// (possibly already-constructed) shared WiFiManager to retry — see
// helix::WiFiManager::retry_async() in wifi_manager.cpp, which re-invokes
// backend_->start_async() and this time performs the real bring-up.
void wifi_backend_esp_allow_hardware_bringup();

// Task 14 — clears the persisted "wifi" NVS creds (ssid+psk). Used ONLY by
// provisioning's own self-healing rollback: if a first-boot portal-initiated
// join fails DEFINITIVELY (wrong password, etc.), the creds connect_network()
// just wrote (unconditionally, before the assoc result is known) are erased
// again, so a reboot mid-failed-provisioning re-enters the portal instead of
// silently retrying a known-bad password forever in the background. Keeps
// single-writer discipline: this lives in the same file as nvs_write_creds()
// rather than provisioning_esp.cpp reaching into NVS itself. Do NOT call this
// from the Settings > Network path — a user-driven join failure there keeps
// the existing on-glass retry behavior; only provisioning's own out-of-box
// flow rolls back.
void wifi_backend_esp_clear_stored_credentials();

// A portal join that failed: puts back the network the portal opened over (erasing the stored
// credentials when there was none) and makes the live station stop retrying the network, so the
// SoftAP stays on one channel while the user tries again.
void wifi_backend_esp_abandon_join();

// The portal's join window. begin() arms it with the credentials the page just sent: until
// end(), connect_network() takes only that pair, and abandon_join() disarms the pair, so a
// connect request queued behind a rolled-back attempt cannot rewrite the erased credentials.
void wifi_backend_esp_portal_join_begin(const std::string& ssid, const std::string& psk);
// With @p join_pending the portal is closing under a join that has not resolved: the namespace goes
// back to what the portal opened over before the window closes. Call from a non-LVGL thread.
void wifi_backend_esp_portal_join_end(bool join_pending = false);

// Stops the station retrying the portal's attempt. LVGL thread only, after the manager's pending
// connect is dropped.
void wifi_backend_esp_stop_join_retries();

// Reads the persisted "wifi" NVS creds without bringing anything up, for the asset recovery
// screen, which joins the network before the app (and its WiFiManager) can start. False when
// no SSID is stored. NVS must already be initialized.
bool wifi_backend_esp_read_stored_credentials(std::string& ssid, std::string& psk);

// Whether a join with the stored credentials has worked, and how many boots since then ended
// without one (join_confirm_policy.h). Both are cleared whenever credentials are written or erased.
void wifi_backend_esp_read_join_state(bool& confirmed, uint32_t& boots_without_join,
                                      bool* flag_readable = nullptr);
void wifi_backend_esp_store_boots_without_join(uint32_t boots);
// Called once the station has an address: the stored network works.
void wifi_backend_esp_mark_join_confirmed();

// The station settings every join uses: the credentials, the weakest auth mode accepted, and an
// all-channel scan that joins the strongest AP for the SSID. False when a credential is longer
// than the driver takes. The backend adds its own BSSID pin, which is runtime steering state.
bool wifi_backend_esp_station_config(wifi_config_t& config, const std::string& ssid,
                                     const std::string& psk);

// Keeps the driver's station config and last-AP record in RAM, never in its NVS namespace.
// Every join sets the config from our own stored credentials, so nothing reads the driver's
// copy back. Call right after esp_wifi_init().
void wifi_backend_esp_keep_driver_config_in_ram();

} // namespace helix
