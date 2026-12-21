// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

/**
 * @file cfs_daemon_sync.h
 * @brief One-frame notice to Creality's local daemon after a CFS slot edit.
 *
 * Creality Print and the Creality Cloud app read slot state from a daemon that
 * serves a WebSocket on 127.0.0.1:9999 and does not watch Klipper's tn_data.
 * After Klipper acknowledges HelixScreen's BOX_MODIFY_TN_DATA write, the CFS
 * backend sends that daemon the notice Creality Print itself sends for an edit:
 *
 *     {"method":"set","params":{"modifyMaterial":{"boxId":1,"id":0,"rfid":"00003",
 *      "type":"PETG","vendor":"Generic","name":"PETG","color":"#0ff0000",
 *      "minTemp":220.0,"maxTemp":270.0,"pressure":"0.04"}}}
 *
 * The notice is best effort: it is queued on a worker, never delays or fails the
 * Klipper write, and every failure ends as a debug log line. The daemon's reply
 * is never read. The ESP32 build has no socket transport and sends nothing.
 *
 * Notices for one bay reach the transport in the order they were posted, and a
 * notice a newer one for the same bay has overtaken drops itself. An older notice
 * that is already sending finishes first, so a pool worker can wait on a bay's
 * lock for at most one transport budget (DaemonEndpoint::total_budget_ms).
 */
namespace helix::cfs {

/// Bay addressing shared with the daemon: units T1..T4 are boxes 1..4 and box 0
/// is the external spool holder, whose one bay is id 0.
inline constexpr int kDaemonBoxCount = 4;
inline constexpr int kDaemonBaysPerBox = 4;

/// The value Creality Print sends for a bay with none.
inline constexpr const char* kDaemonUnsetPressure = "0.04";

/// What one modifyMaterial notice says about a bay.
struct DaemonMaterial {
    int box_id = 0;
    int slot_id = 0;
    std::string rfid; ///< 5-char catalog code, "" when the write carried no known one
    std::string type; ///< material family ("PETG")
    std::string vendor;
    std::string name;
    uint32_t color_rgb = 0; ///< only the low 24 bits are sent
    int min_temp_c = 0;
    int max_temp_c = 0;
    /// The lane's pressure advance; the unset value goes out when the bay has none.
    std::optional<float> pressure_advance;
};

struct DaemonAddress {
    int box_id;
    int slot_id;
};

struct DaemonEndpoint {
    std::string host = "127.0.0.1";
    int port = 9999;
    int connect_timeout_ms = 150;
    int total_budget_ms = 750; ///< one deadline over connect, handshake, send and close
};

/// Global bay index 0..15 -> box index/4 + 1, id index%4; @p external_slot -> box 0,
/// id 0; anything else nullopt.
[[nodiscard]] std::optional<DaemonAddress> daemon_address(int global_index, int external_slot);

/// "#" + the 0RRGGBB value written to Klipper's color_value, lower-case. The alpha
/// byte of a 32-bit color never reaches the leading nibble.
[[nodiscard]] std::string daemon_color(uint32_t color_rgb);

/// The notice's frame text: compact JSON, invalid UTF-8 replaced rather than thrown on.
[[nodiscard]] std::string encode_modify_material(const DaemonMaterial& material);

/// Everything one slot-identity write says, and what the box held before it.
struct SlotWrite {
    int global_index = 0;
    const helix::SlotInfo* slot = nullptr; ///< the slot as it now stands, if any
    std::string material;
    std::string brand;
    std::string catalog_id;
    std::string written_code; ///< material_type code the write sets, "" when it sets none
    std::string held_code;    ///< material_type code the box held before the write
    uint32_t color_rgb = 0;
    std::optional<float> pressure_advance; ///< the lane's K as the write leaves it
};

/// The record for one write, or nullopt when the bay has no address or a color-only
/// write lands on a bay holding no catalog-known material.
///
/// A material-code write describes what the user picked, completed from the code's
/// catalog entry. A color-only write describes the catalog product of the code the
/// box keeps, never the user's pick.
[[nodiscard]] std::optional<DaemonMaterial> daemon_material_for(const SlotWrite& write);

enum class DaemonSendResult {
    Delivered,
    ConnectFailed,
    HandshakeFailed,
    SendFailed,
    TimedOut,
    Unsupported
};

/// Short human label for a debug log.
[[nodiscard]] const char* to_string(DaemonSendResult result);

/// Connect, upgrade, send @p payload as one masked text frame, close. Blocking and
/// bounded by endpoint.total_budget_ms; never call it on the UI thread.
[[nodiscard]] DaemonSendResult send_daemon_frame(const DaemonEndpoint& endpoint,
                                                 const std::string& payload);

using DaemonJobSubmitter = std::function<void(std::function<void()>)>;
using DaemonFrameSender =
    std::function<DaemonSendResult(const DaemonEndpoint&, const std::string&)>;

/// Queue send_daemon_frame on the shared HTTP worker pool; returns at once.
void post_daemon_frame(const DaemonEndpoint& endpoint, const DaemonAddress& bay,
                       std::string payload);

/// The same with the executor and the transport supplied, so a test can hold the
/// queued jobs and run them in any order.
void post_daemon_frame(const DaemonEndpoint& endpoint, const DaemonAddress& bay,
                       std::string payload, const DaemonJobSubmitter& submit,
                       DaemonFrameSender send);

} // namespace helix::cfs
