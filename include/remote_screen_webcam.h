// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
#include "printer_network_state.h"

#include <functional>
#include <optional>
#include <string>

namespace helix {

class IMoonrakerAPI;

/**
 * @brief The Moonraker webcam entry for the built-in screen server.
 *
 * One entry: an iframe of the control page when control is on (tap-to-control
 * inside Mainsail/Fluidd's webcam panel), the MJPEG stream when view only.
 * Behind nginx the URLs are root-relative on @p route; facing the LAN they are
 * absolute on @p lan_ip:@p port. `extra_data` carries kRemoteScreenWebcamMarker so the
 * entry is recognizable under any name. `aspect_ratio` is the served frame's
 * @p frame_w x @p frame_h (remote_screen_aspect_ratio), left out when unknown; Mainsail
 * and Fluidd size the iframe tile by it, and Moonraker would otherwise apply 4:3. Only
 * a new entry takes it: a refresh by uid sends the URLs alone (reconcile_remote_screen_webcam).
 *
 * @return the item for server.webcams.post_item, or nullopt when no entry should
 *         exist: sharing off, or LAN mode with no address a browser could reach.
 */
std::optional<nlohmann::json> remote_screen_webcam_item(const std::string& name, bool enabled,
                                                        bool control, const std::string& route,
                                                        const std::string& lan_ip, int port,
                                                        int frame_w, int frame_h);

/// @p w x @p h in lowest terms as Moonraker's `aspect_ratio` ("800x480" -> "5:3"), which
/// takes any two whole numbers; "" when either side is not positive.
std::string remote_screen_aspect_ratio(int w, int h);

/// The entry's name: kRemoteScreenWebcamName on the Moonraker of this host, with
/// @p hostname added on another host's Moonraker so two screens never share one entry.
std::string remote_screen_webcam_name(bool moonraker_on_this_host, const std::string& hostname);

/// The nginx route to use: @p route only when Moonraker runs on this host. The route is
/// this host's nginx guarding this host's Moonraker; a screen pointed at another
/// printer faces the LAN with pairing.
std::string remote_screen_effective_route(bool moonraker_remote, const std::string& route);

/**
 * @brief Make Moonraker's webcam list hold the screen's entry, or not, tracking it by the
 *        uid Moonraker assigned so the user can rename it freely.
 *
 * With @p item (sharing on): a known uid refreshes that entry's URLs and keeps its name;
 * a 404 means the user deleted it, and it stays deleted until sharing is turned off and
 * on again. With no uid, an entry named @p name or showing the item's snapshot URL is
 * adopted, else a new one is added. Without @p item (sharing off): the entry is removed
 * and its uid forgotten.
 *
 * @param store_uid receives the uid to remember ("" to forget), on Moonraker's callback
 *        thread.
 */
void reconcile_remote_screen_webcam(IMoonrakerAPI& api, const std::optional<nlohmann::json>& item,
                                    const std::string& name, const std::string& known_uid,
                                    std::function<void(const std::string&)> store_uid);

/// Make Moonraker's webcam list match the screen server: post the entry while it is
/// serving with the webcam setting on (refreshing the address on every connect), delete a
/// listed one otherwise.
/// Does nothing until @p locality says where that Moonraker runs, since the entry's
/// name and URLs depend on it.
void sync_remote_screen_webcam(IMoonrakerAPI& api, MoonrakerLocality locality);

/// The same, facing the LAN on @p lan_ip rather than the address this host's interfaces
/// offer ("" when it has none).
void sync_remote_screen_webcam(IMoonrakerAPI& api, MoonrakerLocality locality,
                               const std::string& lan_ip);

} // namespace helix
