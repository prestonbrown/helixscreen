// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file printer_peek.h
 * @brief A watch connection to one printer, for the multi-printer dashboard.
 *
 * Subscribes to the handful of Klipper objects a dashboard tile shows and keeps
 * a PeerStatus from them. Read-only: it sends no G-code and writes nothing to
 * the active printer's state. Main thread only; the client's callbacks hop
 * here through a lifetime token.
 */

#include "async_lifetime_guard.h"
#include "json_fwd.h"
#include "print_eta_estimator.h"
#include "printer_dashboard_model.h"
#include "webcam_selection.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace helix {

class IMoonrakerClient;

/// Where a watched printer lives.
struct PeerTarget {
    std::string printer_id;
    std::string ws_url;    ///< ws://host:port/websocket
    std::string http_base; ///< http://host:port, for relative webcam URLs
};

class PrinterPeek {
  public:
    /// Called on the main thread when anything a tile shows has changed.
    using ChangedCallback = std::function<void()>;

    /// How long a first connection may take before the tile says Offline.
    static constexpr uint32_t kConnectGraceMs = 10000;
    /// How often a connected printer whose Klipper is not ready is asked again:
    /// Moonraker drops subscriptions when Klipper restarts.
    static constexpr uint32_t kResubscribeMs = 5000;
    /// How long a failed job-estimate request waits before it is asked again.
    static constexpr uint32_t kMetadataRetryMs = 30000;

    /// @p client may be null: the printer is unreachable and stays Offline.
    PrinterPeek(PeerTarget target, std::unique_ptr<IMoonrakerClient> client,
                ChangedCallback on_changed);
    ~PrinterPeek();

    PrinterPeek(const PrinterPeek&) = delete;
    PrinterPeek& operator=(const PrinterPeek&) = delete;

    /// Opens the connection. @p now_ms is the caller's monotonic clock.
    void start(uint32_t now_ms);

    /// Settles reach from the client's connection state; call about once a
    /// second. Returns true when reach changed.
    bool poll(uint32_t now_ms);

    [[nodiscard]] const PeerTarget& target() const {
        return target_;
    }
    [[nodiscard]] const dashboard::PeerStatus& status() const {
        return status_;
    }
    /// Seconds the running job has left, or PrintEtaEstimator::kNoEstimate.
    [[nodiscard]] int time_left_s() const {
        return time_left_s_;
    }
    /// The camera the tile shows, resolved to absolute URLs; nullopt for none.
    [[nodiscard]] const std::optional<WebcamInfo>& camera() const {
        return camera_;
    }

    /// Feeds a status object map as a frame would (the subscription response
    /// and every notify_status_update come through here).
    void apply_frame(const nlohmann::json& objects);

  private:
    void on_connected();
    void on_disconnected();
    void subscribe();
    void fetch_webcams();
    void fetch_job_metadata();
    void fetch_last_job_end();
    void recompute_time_left();
    void set_reach(dashboard::Reach reach);
    void notify_changed();

    PeerTarget target_;
    std::unique_ptr<IMoonrakerClient> client_;
    ChangedCallback on_changed_;
    dashboard::PeerStatus status_;
    PrintEtaEstimator eta_;
    int time_left_s_ = PrintEtaEstimator::kNoEstimate;
    std::optional<WebcamInfo> camera_;
    uint64_t notify_id_ = 0;
    uint32_t started_ms_ = 0;
    bool started_ = false;
    /// The last poll() time, and when the last subscribe went out.
    uint32_t now_ms_ = 0;
    uint32_t subscribed_ms_ = 0;
    /// The file whose metadata was last asked for, so a frame does not ask twice.
    std::string metadata_requested_for_;
    /// Set when the request for metadata_requested_for_ failed, at metadata_failed_ms_.
    bool metadata_failed_ = false;
    uint32_t metadata_failed_ms_ = 0;
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix
