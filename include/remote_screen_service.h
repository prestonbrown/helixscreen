// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "lvgl/lvgl.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

namespace helix {

class PairingStore;
class RemoteScreenManager;
class ScreenFrameStore;
namespace web_setup {
class LayoutEndpoint;
class FilesEndpoint;
class PinGate;
class PluginsEndpoint;
class SettingsEndpoint;
class MaterialsEndpoint;
class ThemesEndpoint;
class ZOffsetEndpoint;
class DevicesEndpoint;
class LedsEndpoint;
class LabelsEndpoint;
class SoundsEndpoint;
class IconsEndpoint;
} // namespace web_setup

/// The firmware already runs a screen server of its own (a platform hook exported
/// HELIX_REMOTE_SCREEN=firmware, or set up the fb0 mirror it serves from).
bool remote_screen_firmware_provides();

/// The nginx mount the installer set up, read from @p route_file
/// ("/helixscreen/screen/"); empty when the file is absent or blank.
std::string remote_screen_route(const std::string& route_file);

/**
 * @brief Owns the built-in screen server for the life of the app (main thread).
 *
 * Starts and stops the HTTP server from RemoteScreenSettingsManager, live. The
 * capture sink is attached once and costs nothing while no browser asks.
 */
class RemoteScreenService {
  public:
    static RemoteScreenService& instance();

    RemoteScreenService(const RemoteScreenService&) = delete;
    RemoteScreenService& operator=(const RemoteScreenService&) = delete;

    /// Attach the capture sink to @p screens (null in tests) and start the server
    /// if sharing is on. No-op when the firmware provides its own server.
    void init(RemoteScreenManager* screens);
    /// Track whether a print is running, which lowers the frame rate cap.
    void watch_print_state();
    /// Whether the tracked print state says a print is running.
    bool printing() const {
        return printing_.load();
    }
    /// Start, stop or reconfigure the server to match the settings.
    void apply_settings();

    /// One Web Setup API request whose pairing and cross-site checks passed: the lock
    /// PIN's gate, then the layout or settings endpoint. UI thread; the server's
    /// thread reaches it through run_web_setup()'s handoff.
    SetupReply answer_web_setup(SetupRoute route, const std::string& body,
                                const std::string& pair_token, const std::string& query = {});
    void shutdown();

    /// The periodic work: release a gone viewer's buffers and a press nobody
    /// finished, and keep the remote-control indicator current. Main thread.
    void housekeeping_tick(std::chrono::steady_clock::time_point now);

    bool available() const;
    bool running() const;
    /// A person is watching: the server is up and the viewer page polled within
    /// kViewerIdleMs (ScreenFrameStore::page_viewer_present). Atomics only, any thread.
    bool viewer_active() const;
    /// Bound port while running, else 0.
    int port() const;
    std::shared_ptr<ScreenFrameStore> store() const {
        return store_;
    }

  private:
    RemoteScreenService();
    ~RemoteScreenService();

    void apply_server();
    void stop_server();
    void cancel_housekeeping_timer();
    /// HTTP thread: hand @p e to the UI thread's synthetic pointer and wait until
    /// LVGL has sampled it.
    bool apply_touch(const TouchEvent& e);
    /// HTTP thread: run a Web Setup API request on the UI thread and wait for its answer.
    SetupReply run_web_setup(SetupRoute route, const std::string& body,
                             const std::string& pair_token, const std::string& query);

    std::shared_ptr<ScreenFrameStore> store_;
    std::unique_ptr<ScreenHttpServer> server_;
    bool lan_mode_ = false;
    bool sink_attached_ = false;
    std::shared_ptr<PairingStore> pairing_;
    /// Web Setup's layout routes; UI thread only.
    std::unique_ptr<web_setup::LayoutEndpoint> web_setup_;
    /// Web Setup's settings routes; UI thread only.
    std::unique_ptr<web_setup::SettingsEndpoint> web_settings_;
    /// Web Setup's material table routes; UI thread only.
    std::unique_ptr<web_setup::MaterialsEndpoint> web_materials_;
    /// Web Setup's theme routes; UI thread only.
    std::unique_ptr<web_setup::ThemesEndpoint> web_themes_;
    /// Web Setup's Z offset by material routes; UI thread only.
    std::unique_ptr<web_setup::ZOffsetEndpoint> web_zoffset_;
    /// Web Setup's fans and sensors routes; UI thread only.
    std::unique_ptr<web_setup::DevicesEndpoint> web_devices_;
    /// Web Setup's LED settings routes; UI thread only.
    std::unique_ptr<web_setup::LedsEndpoint> web_leds_;
    /// Web Setup's label printer and barcode scanner routes; UI thread only.
    std::unique_ptr<web_setup::LabelsEndpoint> web_labels_;
    /// Web Setup's log and bundle routes; UI thread only.
    std::unique_ptr<web_setup::FilesEndpoint> web_files_;
    /// Web Setup's plugin routes; UI thread only.
    std::unique_ptr<web_setup::PluginsEndpoint> web_plugins_;
    /// Web Setup's sound theme routes; UI thread only.
    std::unique_ptr<web_setup::SoundsEndpoint> web_sounds_;
    std::unique_ptr<web_setup::IconsEndpoint> web_icons_;
    /// The lock PIN in front of every Web Setup route. UI thread.
    std::unique_ptr<web_setup::PinGate> pin_gate_;
    TouchSession touch_session_;
    /// Read by HTTP handlers; false before the server stops so a waiting touch returns.
    std::atomic<bool> serving_{false};
    /// The pairing code is on this display (housekeeping_tick, from screen_secret_state()).
    std::atomic<bool> pair_code_shown_{false};
    lv_timer_t* housekeeping_timer_ = nullptr;
    std::atomic<bool> printing_{false};
    ObserverGuard print_observer_;
};

} // namespace helix
