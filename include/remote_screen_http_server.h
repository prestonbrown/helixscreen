// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_control.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

class HttpRequest; // NAMESPACE_OK: libhv declares it globally

namespace helix {

class ScreenFrameStore;
struct SnapshotRateCap;
struct EncodedSnapshot;

/// snapshot.jpg?viewer=1 is the HelixScreen viewer page's poll (assets/remote_screen/index.html),
/// the only request that counts as a person watching.
constexpr const char* kViewerPageParam = "viewer";

/// The longest If-None-Match a snapshot request may carry and still be read; a longer one
/// is ignored and the frame is sent whole. The page sends one tag of 18 bytes.
constexpr size_t kMaxIfNoneMatchBytes = 256;

/**
 * @brief Whether a snapshot request already holds the frame it would be sent.
 *
 * True when @p if_none_match (the request's header, at most kMaxIfNoneMatchBytes) lists
 * @p etag, the tag of exactly the bytes a 200 would carry, so a 304 tells the client
 * nothing it was not already given. Entries are comma-separated and may carry the weak
 * prefix `W/`; `*` matches nothing, so a client cannot ask never to be sent a frame.
 */
bool snapshot_not_modified(std::string_view if_none_match, std::string_view etag);

struct ScreenServerConfig {
    /// "127.0.0.1" behind an nginx route, "0.0.0.0" when the server faces the LAN.
    std::string bind_host = "127.0.0.1";
    int port = 7130; ///< 0 = ephemeral (tests).
    bool control_allowed = false;
    /// Facing the LAN with nothing in front: control needs a paired browser.
    bool lan_mode = false;
    /// Facing the LAN, whether control needs a paired browser. Off, a request without a
    /// token is accepted only when its Host addresses the device (touch_pairing).
    bool pairing_required = true;
    /// This device's host name, for the Host check while pairing is off.
    std::string device_hostname;
    std::string page_path = "assets/remote_screen/index.html";
};

/// What the server needs from the app. Called on the HTTP thread, so an
/// implementation that touches LVGL queues the work to the UI thread.
struct ScreenServerHooks {
    /// Invalidate the whole display so the next flush repaints every pixel.
    std::function<void()> request_full_redraw;
    std::function<bool()> is_printing;
    /// Drive the screen with one pointer event; false when the UI never sampled it.
    /// Blocks until it has (a tap's press must be seen before its release arrives).
    std::function<bool(const TouchEvent&)> apply_touch;
    /// Paired browsers when the server faces the LAN; null behind nginx.
    std::shared_ptr<PairingStore> pairing;
};

/**
 * @brief The built-in screen server: the UI as a JPEG for Mainsail/Fluidd, on its own port.
 *
 * Routes, all relative to the mount point (nginx strips its prefix):
 *   GET /snapshot.jpg  one JPEG of the current screen (query strings ignored)
 *   GET /info          {"w","h","control","paired"} so the page can size itself, plus
 *                      "reason":"host_not_allowed" when pairing is off and Host is refused
 *   GET /stream.mjpg   multipart MJPEG at the same rate cap, one part per new frame
 *   GET /              the control page
 *   POST /touch        {"type":"down|move|up","x","y"} in image pixels (control on)
 *   POST /pair         {"code":"123456"}, answered with the browser's token (LAN mode)
 *
 * One libhv worker thread. A request may block for up to kFirstFrameWaitMs while
 * a full repaint lands; stop() wakes it.
 */
class ScreenHttpServer {
  public:
    ScreenHttpServer(std::shared_ptr<ScreenFrameStore> store, ScreenServerHooks hooks);
    ~ScreenHttpServer();

    ScreenHttpServer(const ScreenHttpServer&) = delete;
    ScreenHttpServer& operator=(const ScreenHttpServer&) = delete;

    /// Bind and start serving. False, with nothing running, when the port cannot be bound.
    bool start(const ScreenServerConfig& cfg);
    /// Idempotent.
    void stop();
    /// The bound port, or 0 when stopped.
    int port() const;

    void set_control_allowed(bool allowed);
    void set_pairing_required(bool required);

  private:
    /// Behind nginx every request that reached us is authenticated; on the LAN, one
    /// carrying a paired browser's token in kPairHeaderName, or, with pairing off, one
    /// addressed to the device directly.
    TouchPairing request_pairing(::HttpRequest* req) const;

    struct Impl;
    /// The stream thread: encodes each new frame and posts it to the event loop.
    void run_streams(Impl* impl, SnapshotRateCap cap);
    /// Event loop thread only: one JPEG part to every open stream.mjpg ready for it.
    static void deliver_frame(Impl* impl, const EncodedSnapshot& snap);
    /// Event loop thread only: drops streams whose client has gone.
    static void prune_closed_streams(Impl* impl);
    /// Event loop thread only: hands the stream count to the stream thread.
    static void publish_stream_count(Impl* impl);
    std::unique_ptr<Impl> impl_;
    std::shared_ptr<ScreenFrameStore> store_;
    ScreenServerHooks hooks_;
    ScreenServerConfig cfg_;
    std::atomic<bool> control_allowed_{false};
    std::atomic<bool> pairing_required_{true};
    int port_ = 0;
};

} // namespace helix
