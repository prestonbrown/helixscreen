// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_control.h"
#include "system/usage_actions.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

class HttpRequest;  // NAMESPACE_OK: libhv declares it globally
class HttpResponse; // NAMESPACE_OK: libhv declares it globally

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

/// The Web Setup API routes the server hands to the app (ScreenServerHooks::web_setup).
enum class SetupRoute {
    GetLayout,
    ApplyLayout,
    RevertLayout,
    GetSettings,
    ApplySettings,
    RevertSettings,
    GetMaterials,
    ApplyMaterials,
    RevertMaterials,
    GetThemes,
    SaveTheme,
    RevertTheme,
    GetZOffset,
    ApplyZOffset,
    RevertZOffset,
    GetDevices,
    ApplyDevices,
    RevertDevices,
    GetLeds,
    ApplyLeds,
    RevertLeds,
    GetLabels,
    ApplyLabels,
    RevertLabels,
    Unlock,           ///< POST setup/api/unlock: the lock PIN, when one is set (web_setup::PinGate)
    GetLog,           ///< GET setup/api/log?lines=N: the log's newest lines, redacted
    DownloadLog,      ///< GET setup/api/log/download: the whole log, redacted
    StartBundle,      ///< POST setup/api/bundle: make a debug bundle
    GetBundle,        ///< GET setup/api/bundle: whether one is being made or ready
    SendBundle,       ///< POST setup/api/bundle/send: send a bundle to the developers
    DownloadBundle,   ///< GET setup/api/bundle/download: the last bundle made
    GetPlugins,       ///< GET setup/api/plugins: the Lua plugins and their settings
    EnablePlugin,     ///< POST setup/api/plugins/enable
    DisablePlugin,    ///< POST setup/api/plugins/disable
    SetPluginSetting, ///< POST setup/api/plugins/setting
    GetPluginLog,     ///< GET setup/api/plugins/log?id=: one plugin's output
    GetSounds,        ///< GET setup/api/sounds: the sound themes
    UploadSound,      ///< POST setup/api/upload/sound?name=: a theme file, streamed
    DownloadSound,    ///< GET setup/api/sounds/file?name=: a user theme's file
    DeleteSound,      ///< POST setup/api/sounds/delete
    GetIcons,         ///< GET setup/api/icons: the user's icon folder
    UploadIcon,       ///< POST setup/api/upload/icon?name=: a PNG, JPG or BMP, streamed
    DownloadIcon,     ///< GET setup/api/icons/file?name=: an icon's source file
    DeleteIcon,       ///< POST setup/api/icons/delete
    RevertIcons,      ///< POST setup/api/icons/revert: undo the last upload or delete
    GetHistory,       ///< GET setup/api/history: calibration results, hardware health
    Count             ///< Not a route: how many there are, for walking them all
};

/// Whether @p route changes something, so it must pass touch's cross-site rules.
bool setup_route_changes_state(SetupRoute route);

/// The feature use a successful @p route counts (a Web Setup page applying its
/// changes), or nullopt for a route that counts none.
std::optional<usage::Action> setup_route_usage_action(SetupRoute route);

/**
 * @brief A response body handed out a piece at a time (a log, a bundle)
 *
 * The server calls next() on an HttpExecutor worker, never on its event loop or the
 * UI thread, and never on two threads at once; it asks for the next piece only once
 * the socket has taken the last, so one piece at a time is in memory.
 */
class SetupDownload {
  public:
    enum class Piece {
        More,  ///< @p out holds the next piece (it may be empty)
        Done,  ///< Nothing is left; @p out may hold a last piece
        Failed ///< The source broke: the response ends broken, never short and whole-looking
    };
    virtual ~SetupDownload() = default;
    virtual Piece next(std::string& out) = 0;
};

struct SetupReply;

/**
 * @brief Where an upload route's body goes as it arrives
 *
 * Handed out by the app when it accepts an upload (SetupReply::upload), before any of
 * the body is read. The server calls it on its event loop: write() for each piece as
 * it arrives, then finish() once the whole declared length has. Destroyed without a
 * successful finish() (a disconnect, a write error, a refusal), it leaves nothing
 * behind.
 */
class SetupUpload {
  public:
    virtual ~SetupUpload() = default;
    /// Appends one piece; false stops the upload.
    virtual bool write(const char* data, size_t size) = 0;
    /// Validates what arrived and moves it into place; the answer to send.
    virtual SetupReply finish() = 0;
};

/// A Web Setup API answer: the HTTP status and, when not empty, a JSON body; or a
/// download, streamed with @p content_type and, when @p filename is set, as an attachment.
struct SetupReply {
    SetupReply(int status_ = 200, std::string body_ = {})
        : status(status_), body(std::move(body_)) {}

    int status = 200;
    std::string body;
    std::shared_ptr<SetupDownload> download;
    /// An accepted upload: the server streams the body into it.
    std::shared_ptr<SetupUpload> upload;
    std::string content_type;
    std::string filename;
};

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
    /// The Web Setup page's files, served under /setup/, and its icons.ttf.
    std::string setup_dir = "assets/web/setup";
    /// How long one Web Setup upload may take from its headers to its last byte; a
    /// browser that stalls mid-body would otherwise hold the one upload slot.
    int upload_deadline_ms = 60 * 1000;
    /// A connection that sends and receives nothing for this long is closed (libhv's
    /// keep-alive timer, reset by every byte either way): an idle keep-alive socket, or
    /// a client gone silent mid-headers or mid-body, gives its slot back within it. It
    /// does not bound a client that keeps dripping bytes. stream.mjpg is exempt: a
    /// still screen sends it nothing for as long as it stays still.
    int idle_timeout_ms = 10 * 1000;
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
    /// Paired browsers. Touch consults it only facing the LAN; Web Setup always.
    std::shared_ptr<PairingStore> pairing;
    /// True while the pairing code is on the device's display. POST pair accepts a
    /// code only then; null refuses every pairing.
    std::function<bool()> pair_code_shown;
    /// Answer a Web Setup API request whose pairing and cross-site checks passed, with
    /// the pair token it was made with (the lock PIN unlocks one token). Blocks until
    /// the UI thread has answered or given up. Null answers 503.
    /// @p query is the request's query string (`lines=200`), for the routes that read one.
    /// For an upload route, called once the headers are in, @p body is the request's
    /// Content-Length: the body itself goes to the SetupUpload the reply hands back.
    std::function<SetupReply(SetupRoute, const std::string& body, const std::string& pair_token,
                             const std::string& query)>
        web_setup;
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
 *   GET /setup/        Web Setup: its page and files (setup_dir), and fonts/icons.ttf
 *   GET|POST /setup/api/layout, POST /setup/api/layout/revert
 *                      the home layout, through hooks.web_setup; paired browsers only
 *   /setup/api/settings, /setup/api/unlock, /setup/api/log, /setup/api/bundle
 *                      the same way; a reply with a download streams it chunk by chunk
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
    /// Whether the request counts as paired for control, in both modes: a paired
    /// browser's token in kPairHeaderName, or, with pairing off, a request addressed to
    /// the device directly (touch_pairing). Behind nginx a DNS-rebound host name passes
    /// the Origin check and the nginx auth, but neither a token held in the page's
    /// storage nor the device's own address travels with it. Web Setup never uses this:
    /// it asks for the token itself.
    TouchPairing request_pairing(::HttpRequest* req) const;

    /// An upload route at its headers: the same auth as setup_api, then 503 when
    /// another upload is running (@p busy), then the app's answer, whose SetupUpload
    /// (when it accepts) takes the body. Event loop thread.
    SetupReply begin_upload(::HttpRequest* req, SetupRoute route, bool busy);

    /// Auth for one API request, then hand it to hooks_.web_setup. A JSON answer goes
    /// into @p resp; a download is handed back in @p download for the caller to stream.
    /// Event loop thread.
    int setup_api(::HttpRequest* req, ::HttpResponse* resp, SetupRoute route, SetupReply& download);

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
