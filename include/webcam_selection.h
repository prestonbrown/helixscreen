// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Which of a printer's webcams a camera view shows.
//
// Moonraker's `server.webcams.list` can carry several cameras. PrinterState
// keeps that whole list (see PrinterCapabilitiesState::set_webcams) and every
// camera view resolves its feed through the pure functions here: the auto-pick
// is the default, and a camera widget configured with a `source` (a webcam
// NAME, which survives a DHCP move where an absolute URL would not) gets that
// camera when it is present and usable, the auto-pick otherwise.
//
// Everything here is a pure function over WebcamInfo values: no printer, no
// network, no display, so the selection rule is testable on its own.

#include "json_fwd.h"
#include "moonraker_types.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/**
 * @brief Decide whether a webcam snapshot_url is a usable image endpoint.
 *
 * Moonraker webcam entries advertise a snapshot_url, but some "services"
 * (e.g. the Creality K2's "iframe" viewer) point it at an HTML page rather
 * than a JPEG. Polling such a URL would never yield a decodable frame, so
 * discovery rejects it up front instead of letting CameraStream spin on it.
 *
 * Rules:
 *   - empty            -> false
 *   - path ends .html  -> false (case-insensitive)
 *   - contains action=snapshot, or path ends .jpg/.jpeg/.png -> true
 *   - anything else    -> true (conservative: bare hosts, query-only URLs)
 */
[[nodiscard]] bool is_usable_snapshot_url(const std::string& snapshot_url);

/// The name the built-in screen server registers its webcam under (#1825).
constexpr const char* kRemoteScreenWebcamName = "HelixScreen Screen";
/// The `extra_data` key a screen server's entry carries.
constexpr const char* kRemoteScreenWebcamMarker = "helixscreen_screen";

namespace webcam {

/// A screen registered by a built-in screen server: ours, or another screen's on the
/// same Moonraker. Never a camera feed: a screen is not a view of the printer.
[[nodiscard]] bool is_own_screen_webcam(const WebcamInfo& cam);

/// Read one `server.webcams.list` entry. Unknown or missing fields keep the
/// WebcamInfo defaults; `unavailable_reason` is always empty here (discovery
/// fills it after its health checks).
[[nodiscard]] WebcamInfo parse_webcam_entry(const nlohmann::json& entry);

/**
 * @brief Resolve a relative webcam URL against a printer's HTTP base, in place.
 *
 * Moonraker webcam URLs are often relative paths ("/webcam/?action=stream").
 * @p base is "http://HOST" or "http://HOST:PORT". Port handling:
 *   - Moonraker's own API port (7125): the webcam is served by the reverse proxy,
 *     conventionally nginx on :80, so the port is dropped.
 *   - Any other port (a reverse-proxy port such as a K2's :4408): the frontend that
 *     serves the webcam is on that port, so it is kept.
 *   - No port: the base as-is.
 * Absolute URLs, and any URL when @p base is empty, are left unchanged.
 */
void resolve_webcam_url_against(const std::string& base, std::string& url);

/// MJPEG-family service identifiers ("mjpegstreamer", "mjpegstreamer-adaptive",
/// "ustreamer", ...). These are the only families CameraStream decodes as a live
/// stream; every other service (webrtc-*, ipcamera, hlsstream, ...) returns
/// HTML/SDP/HLS from its stream_url and is only usable by snapshot polling.
[[nodiscard]] bool is_mjpeg_service(const std::string& service);

/// The video type of a service HelixScreen cannot play ("WebRTC", "HLS",
/// "RTSP"), or "" when the service names none of them.
[[nodiscard]] std::string video_type_name(const std::string& service);

/// True when a camera view could show this entry: enabled, not flagged
/// unavailable, and offering either an MJPEG stream or a usable snapshot.
[[nodiscard]] bool is_usable(const WebcamInfo& cam);

/// The URLs CameraStream should be handed for this entry. A non-MJPEG service
/// comes back with `stream_url` cleared so the stream goes straight to
/// snapshot polling rather than burning its failover attempts on a WebRTC or
/// HLS endpoint.
[[nodiscard]] WebcamInfo feed_for(const WebcamInfo& cam);

/// The default camera: the first usable MJPEG entry, else the first usable
/// entry with a snapshot. Order is Moonraker's list order.
/// @return index into @p cams, or nullopt when nothing is usable.
[[nodiscard]] std::optional<size_t> auto_pick_index(const std::vector<WebcamInfo>& cams);

/// What a detection saw and what it published for it, entry by entry. A camera
/// port found by probing is in @c published only, after the listed ones.
struct WebcamDetection {
    std::vector<WebcamInfo> listed;
    std::vector<WebcamInfo> published;
};

/// Carry over what @p before found out about cameras that are still listed the
/// same way: a camera that worked stays usable, with the addresses that worked,
/// whatever a check made while it is streaming would say.
/// @return true when the auto-pick is the one @p before checked, so it needs no
///         new check. False when nothing in @p cams is usable.
bool keep_working(std::vector<WebcamInfo>& cams, const WebcamDetection& before);

/// feed_for() of the auto-pick, or nullopt when nothing is usable.
[[nodiscard]] std::optional<WebcamInfo> auto_pick(const std::vector<WebcamInfo>& cams);

/// The feed for a configured source. @p source names a webcam (empty = no
/// preference). The named camera wins when it is in the list and usable;
/// otherwise — absent, disabled (never listed), service down, unreachable —
/// the auto-pick does, so a stale preference degrades to the default rather
/// than to "No Camera".
[[nodiscard]] std::optional<WebcamInfo> select_webcam(const std::vector<WebcamInfo>& cams,
                                                      const std::string& source);

/// Where the spool-label scan reads from, and whether the bed moves for it.
struct ScanSource {
    enum class Kind {
        Scanner, ///< a barcode scanner reads the label: no camera, no bed move
        Camera,  ///< `camera` names the webcam to show (empty: an unnamed local feed)
        None,    ///< no scanner and no usable camera
    };
    Kind kind = Kind::None;
    std::string camera;
    bool move_bed = false; ///< the printer's own camera: lower the bed to hold the spool in view
};

/// The best source for a label scan: an attached scanner, else the camera named by
/// @p setting ("" = Auto, the default camera), else the default camera when that name
/// is not listed and usable. Only the default camera moves the bed; any other camera
/// is held up to the spool by hand.
[[nodiscard]] ScanSource pick_scan_source(bool scanner_present, const std::string& setting,
                                          const std::vector<WebcamInfo>& cams);

/// The camera a print's photos are taken with: of the enabled cameras with a
/// usable snapshot URL (screens excluded), the first MJPEG one, else the
/// first. The HelixPrint plugin applies the same rule
/// (moonraker-plugin/helix_photos.py#pick_snapshot_url), so the plugin and
/// the screen photograph the same camera.
[[nodiscard]] std::optional<WebcamInfo> photo_pick(const std::vector<WebcamInfo>& cams);

/// What picking a camera gets, as the pickers say it.
enum class CameraNote {
    None,         ///< a live stream
    SnapshotOnly, ///< stills of a video CameraStream cannot decode
    Unavailable,  ///< nothing for now
};

struct CameraChoice {
    std::string name;
    CameraNote note = CameraNote::None;
};

/// The named cameras a picker lists, in Moonraker's order.
[[nodiscard]] std::vector<CameraChoice> camera_choices(const std::vector<WebcamInfo>& cams);

/// What a tap on a camera switch button does.
struct CameraStep {
    enum class Kind {
        None, ///< no other camera can be shown: there is no button
        Flip, ///< show `to`, the other of the two
        List, ///< three or more: the user picks
    };
    Kind kind = Kind::None;
    std::string to;
};

/// The step from a view showing camera @p shown, counting the named cameras
/// that can be shown.
[[nodiscard]] CameraStep next_camera(const std::vector<WebcamInfo>& cams, const std::string& shown);

/// True when @p source names a camera that select_webcam() would honor. False
/// for an empty source and for a fallback to the auto-pick.
[[nodiscard]] bool source_is_honored(const std::vector<WebcamInfo>& cams,
                                     const std::string& source);

/// The snapshot an MJPEG camera serves by the mjpg-streamer convention, which
/// ustreamer and crowsnest follow too: `action=snapshot` where the stream URL has
/// `action=stream`, else `/?action=snapshot` on the stream's host and port. Empty
/// for a non-MJPEG service or a stream URL that is not absolute http(s).
[[nodiscard]] std::string conventional_snapshot_url(const WebcamInfo& cam);

/// Answers whether an absolute URL is live (a 200 within the probe's budget).
using UrlProbe = std::function<bool(const std::string&)>;

/// Checks the auto-pick's absolute addresses and returns the auto-pick after.
///
/// A snapshot_url that answers, or a relative one, leaves the camera alone. When it
/// does not, an MJPEG camera whose stream answers stays available: its snapshot
/// becomes conventional_snapshot_url() if that answers, else none (stream only).
/// A camera with neither is marked unavailable ("unreachable at <snapshot>") and
/// the auto-pick moves on. @p stream_answers must read only the status line, since
/// a live MJPEG body never ends. @p image_answers checks the conventional snapshot,
/// which nobody registered, so it must be a picture and not any page that answers.
/// The replacement lives only in this discovery's list; nothing writes it back.
[[nodiscard]] std::optional<size_t> check_auto_pick_reachable(std::vector<WebcamInfo>& cams,
                                                              const UrlProbe& snapshot_answers,
                                                              const UrlProbe& stream_answers,
                                                              const UrlProbe& image_answers);

/// Whether discovery probes this machine's loopback camera ports: only when the
/// board allows it (@p board_allows) and @p moonraker_host is this machine. On a
/// screen that reaches a printer over the network, 127.0.0.1 is the screen.
[[nodiscard]] bool should_probe_local_cameras(bool board_allows, const std::string& moonraker_host);

} // namespace webcam
} // namespace helix
