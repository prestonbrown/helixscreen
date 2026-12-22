// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cfs_daemon_sync.h"

#include "cfs_status_parse.h"
#include "core/base64_field.h"
#include "core/http_executor.h"
#include "external_spool_slot.h"
#include "filament_catalog.h"
#include "json_utils.h"
#include "lane_pressure_advance.h"
#include "random_bytes.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string_view>

#if !defined(HELIX_PLATFORM_ESP32)
#include "hv/hsocket.h"
#include "hv/wsdef.h"

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace helix::cfs {

namespace {

using helix::printer::CfsMaterialDb;
using helix::printer::FilamentCatalog;

constexpr const char* kLogTag = "[AMS CFS]";

// ---------------------------------------------------------------------------
// The record
// ---------------------------------------------------------------------------

/// The catalog product for a stripped material code, or null when empty or unknown.
const helix::printer::EffectiveFilament* product_for_code(const FilamentCatalog* catalog,
                                                          const std::string& stripped_code) {
    if (catalog == nullptr || stripped_code.empty()) {
        return nullptr;
    }
    return catalog->resolve_code("cfs", stripped_code);
}

/// Fills type, vendor, name and temperatures from a catalog product. The name falls
/// back to the type, so a product without a label still names its material.
void fill_from_product(DaemonMaterial& out, const helix::printer::EffectiveFilament& product) {
    out.type = product.type;
    out.vendor = product.brand;
    out.name = product.name.empty() ? product.type : product.name;
    out.min_temp_c = product.nozzle_min;
    out.max_temp_c = product.nozzle_max;
}

/// A write that sets a material code: the user's pick, completed from the catalog.
DaemonMaterial describe_material_write(const SlotWrite& write, const FilamentCatalog* catalog,
                                       const std::string& code) {
    DaemonMaterial out;
    const auto* coded = product_for_code(catalog, code);
    const auto* entry = coded;
    if (entry == nullptr && catalog != nullptr && !write.catalog_id.empty()) {
        entry = catalog->resolve_id(write.catalog_id);
    }

    out.rfid = coded != nullptr ? code : std::string{};
    out.type = !write.material.empty() ? write.material : (entry ? entry->type : std::string{});
    // A tag UID the reader could not decode is no brand.
    out.vendor = (!write.brand.empty() && !is_raw_tag_uid(write.brand))
                     ? write.brand
                     : (entry ? entry->brand : std::string{});

    const helix::SlotInfo* slot = write.slot;
    if (slot != nullptr && !slot->product_name.empty()) {
        out.name = slot->product_name;
    } else if (entry != nullptr && !entry->name.empty()) {
        out.name = entry->name;
    } else {
        out.name = out.type;
    }

    if (slot != nullptr && slot->nozzle_temp_min > 0 && slot->nozzle_temp_max > 0) {
        out.min_temp_c = slot->nozzle_temp_min;
        out.max_temp_c = slot->nozzle_temp_max;
    } else if (entry != nullptr) {
        out.min_temp_c = entry->nozzle_min;
        out.max_temp_c = entry->nozzle_max;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Time budget
// ---------------------------------------------------------------------------

/// One deadline for a whole send; every step asks it how long is left.
class Deadline {
  public:
    explicit Deadline(int budget_ms)
        : end_(std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms)) {}

    [[nodiscard]] int remaining_ms() const {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            end_ - std::chrono::steady_clock::now());
        return static_cast<int>(std::max<std::chrono::milliseconds::rep>(left.count(), 0));
    }
    [[nodiscard]] bool expired() const {
        return remaining_ms() == 0;
    }

  private:
    std::chrono::steady_clock::time_point end_;
};

// ---------------------------------------------------------------------------
// Per-bay ordering
// ---------------------------------------------------------------------------

constexpr int kBayCount = (kDaemonBoxCount + 1) * kDaemonBaysPerBox;

struct BayOrder {
    std::atomic<uint64_t> newest{0}; ///< sequence number of the latest posted notice
    std::mutex send_lock;            ///< held across "still newest?" and the send
};

/// Box 0 is the external holder, so the table covers box 0..4 times id 0..3.
std::optional<size_t> bay_slot(const DaemonAddress& bay) {
    if (bay.box_id < 0 || bay.box_id > kDaemonBoxCount || bay.slot_id < 0 ||
        bay.slot_id >= kDaemonBaysPerBox) {
        return std::nullopt;
    }
    return static_cast<size_t>(bay.box_id * kDaemonBaysPerBox + bay.slot_id);
}

/// Process-wide: queued jobs outlive the backend that posted them.
BayOrder& bay_order(size_t slot) {
    static std::array<BayOrder, kBayCount> table;
    return table[slot];
}

double ms_since(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since)
        .count();
}

void send_and_log(const DaemonEndpoint& endpoint, const std::string& payload,
                  const DaemonFrameSender& send) {
    const auto start = std::chrono::steady_clock::now();
    const DaemonSendResult result = send(endpoint, payload);
    spdlog::debug("{} daemon slot notice to {}:{}: {} ({:.0f} ms)", kLogTag, endpoint.host,
                  endpoint.port, to_string(result), ms_since(start));
}

#if !defined(HELIX_PLATFORM_ESP32)

// ---------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------

constexpr size_t kMaxResponseHead = 8192;
constexpr std::string_view kUpgradeAccepted = "HTTP/1.1 101";

class Socket {
  public:
    explicit Socket(int fd) : fd_(fd) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    [[nodiscard]] int fd() const {
        return fd_;
    }
    [[nodiscard]] bool valid() const {
        return fd_ >= 0;
    }

  private:
    int fd_;
};

/// True when @p fd reported @p events before the deadline.
bool wait_for_socket(int fd, short events, const Deadline& deadline) {
    while (true) {
        const int left = deadline.remaining_ms();
        if (left == 0) {
            return false;
        }
        pollfd pfd{fd, events, 0};
        const int ready = ::poll(&pfd, 1, left);
        if (ready > 0) {
            return true;
        }
        if (ready < 0 && errno != EINTR) {
            return false;
        }
    }
}

bool set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

/// Writes every byte before the deadline.
bool send_all(int fd, std::string_view data, const Deadline& deadline) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), kSendFlags);
        if (n > 0) {
            data.remove_prefix(static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!wait_for_socket(fd, POLLOUT, deadline)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

enum class ReadOutcome { Data, Closed, TimedOut, Failed };

ReadOutcome read_some(int fd, std::string& into, const Deadline& deadline) {
    if (!wait_for_socket(fd, POLLIN, deadline)) {
        return ReadOutcome::TimedOut;
    }
    char buf[1024];
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n > 0) {
        into.append(buf, static_cast<size_t>(n));
        return ReadOutcome::Data;
    }
    if (n == 0) {
        return ReadOutcome::Closed;
    }
    return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? ReadOutcome::Data
                                                                       : ReadOutcome::Failed;
}

std::string upgrade_request(const DaemonEndpoint& endpoint) {
    unsigned char raw[16];
    helix::fill_random_bytes(raw, sizeof(raw));
    const std::string key =
        helix::encode_b64_field(std::string(reinterpret_cast<const char*>(raw), sizeof(raw)));
    return "GET / HTTP/1.1\r\nHost: " + endpoint.host + ":" + std::to_string(endpoint.port) +
           "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
           "Sec-WebSocket-Key: " +
           key + "\r\n\r\n";
}

/// One masked client frame; the mask comes from the shared random source.
/// Empty when the payload is too large for the frame builder.
std::string client_frame(std::string_view payload, enum ws_opcode opcode) {
    if (payload.size() > static_cast<size_t>(std::numeric_limits<int>::max() / 2)) {
        return {};
    }
    char mask[4];
    helix::fill_random_bytes(reinterpret_cast<unsigned char*>(mask), sizeof(mask));
    std::string frame(
        static_cast<size_t>(ws_calc_frame_size(static_cast<int>(payload.size()), true)), '\0');
    const int built = ws_build_frame(frame.data(), payload.data(), static_cast<int>(payload.size()),
                                     mask, true, opcode, true);
    frame.resize(built > 0 ? static_cast<size_t>(built) : 0);
    return frame;
}

/// Reads until the blank line ends the response head, the head outgrows the cap,
/// or the peer or the deadline ends it.
DaemonSendResult read_upgrade_status(int fd, const Deadline& deadline) {
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos && head.size() <= kMaxResponseHead) {
        const ReadOutcome outcome = read_some(fd, head, deadline);
        if (outcome == ReadOutcome::TimedOut || outcome == ReadOutcome::Closed ||
            outcome == ReadOutcome::Failed) {
            return deadline.expired() ? DaemonSendResult::TimedOut
                                      : DaemonSendResult::HandshakeFailed;
        }
    }
    return std::string_view(head).substr(0, kUpgradeAccepted.size()) == kUpgradeAccepted
               ? DaemonSendResult::Delivered
               : DaemonSendResult::HandshakeFailed;
}

/// Hanging up with unread peer data sends a TCP reset that can discard the frame
/// before the daemon reads it, so read until the peer closes or time runs out.
void close_politely(int fd, const Deadline& deadline) {
    if (!send_all(fd, client_frame({}, WS_OPCODE_CLOSE), deadline)) {
        return;
    }
    ::shutdown(fd, SHUT_WR);
    std::string discard;
    while (read_some(fd, discard, deadline) == ReadOutcome::Data) {
        discard.clear();
    }
}

#endif // !HELIX_PLATFORM_ESP32

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::optional<DaemonAddress> daemon_address(int global_index, int external_slot) {
    if (global_index == external_slot) {
        return DaemonAddress{0, 0};
    }
    if (global_index < 0 || global_index >= kDaemonBoxCount * kDaemonBaysPerBox) {
        return std::nullopt;
    }
    return DaemonAddress{global_index / kDaemonBaysPerBox + 1, global_index % kDaemonBaysPerBox};
}

std::string daemon_color(uint32_t color_rgb) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#0%06x", color_rgb & 0xFFFFFFu);
    return buf;
}

std::string encode_modify_material(const DaemonMaterial& material) {
    std::string pressure = kDaemonUnsetPressure;
    if (material.pressure_advance && helix::lane_pa::valid_k(*material.pressure_advance)) {
        char text[16];
        std::snprintf(text, sizeof(text), "%.3f", static_cast<double>(*material.pressure_advance));
        pressure = text;
    }
    const nlohmann::json frame = {{"method", "set"},
                                  {"params",
                                   {{"modifyMaterial",
                                     {{"boxId", material.box_id},
                                      {"id", material.slot_id},
                                      {"rfid", material.rfid},
                                      {"type", material.type},
                                      {"vendor", material.vendor},
                                      {"name", material.name},
                                      {"color", daemon_color(material.color_rgb)},
                                      {"minTemp", static_cast<double>(material.min_temp_c)},
                                      {"maxTemp", static_cast<double>(material.max_temp_c)},
                                      {"pressure", pressure}}}}}};
    return helix::json_util::safe_dump(frame);
}

std::optional<DaemonMaterial> daemon_material_for(const SlotWrite& write) {
    const auto address = daemon_address(write.global_index, helix::ui::kExternalSpoolSlot);
    if (!address) {
        return std::nullopt;
    }
    const auto catalog = FilamentCatalog::load_codes_cached("cfs");
    const std::string code = CfsMaterialDb::strip_code(write.written_code);

    DaemonMaterial out;
    if (!code.empty()) {
        out = describe_material_write(write, catalog.get(), code);
    } else {
        // The box keeps its old code, so the notice describes that code's product
        // and nothing the user picked; a bay holding no known material has none.
        const auto* held =
            product_for_code(catalog.get(), CfsMaterialDb::strip_code(write.held_code));
        if (held == nullptr) {
            return std::nullopt;
        }
        fill_from_product(out, *held);
    }
    out.box_id = address->box_id;
    out.slot_id = address->slot_id;
    out.color_rgb = write.color_rgb;
    out.pressure_advance = write.pressure_advance;
    return out;
}

const char* to_string(DaemonSendResult result) {
    switch (result) {
    case DaemonSendResult::Delivered:
        return "delivered";
    case DaemonSendResult::ConnectFailed:
        return "nothing listening";
    case DaemonSendResult::HandshakeFailed:
        return "handshake refused";
    case DaemonSendResult::SendFailed:
        return "send failed";
    case DaemonSendResult::TimedOut:
        return "timed out";
    case DaemonSendResult::Unsupported:
        return "no transport in this build";
    }
    return "unknown";
}

#if defined(HELIX_PLATFORM_ESP32)

DaemonSendResult send_daemon_frame(const DaemonEndpoint&, const std::string&) {
    return DaemonSendResult::Unsupported;
}

#else

DaemonSendResult send_daemon_frame(const DaemonEndpoint& endpoint, const std::string& payload) {
    const Deadline deadline(endpoint.total_budget_ms);
    const int connect_ms = std::min(endpoint.connect_timeout_ms, deadline.remaining_ms());
    if (connect_ms <= 0) {
        return DaemonSendResult::TimedOut;
    }
    Socket sock(ConnectTimeout(endpoint.host.c_str(), endpoint.port, connect_ms));
    if (!sock.valid() || !set_nonblocking(sock.fd())) {
        return DaemonSendResult::ConnectFailed;
    }

    const auto send_failure = [&] {
        return deadline.expired() ? DaemonSendResult::TimedOut : DaemonSendResult::SendFailed;
    };
    if (!send_all(sock.fd(), upgrade_request(endpoint), deadline)) {
        return send_failure();
    }
    if (const auto head = read_upgrade_status(sock.fd(), deadline);
        head != DaemonSendResult::Delivered) {
        return head;
    }
    const std::string frame = client_frame(payload, WS_OPCODE_TEXT);
    if (frame.empty()) {
        return DaemonSendResult::SendFailed; // nothing went out
    }
    if (!send_all(sock.fd(), frame, deadline)) {
        return send_failure();
    }
    close_politely(sock.fd(), deadline);
    return DaemonSendResult::Delivered;
}

#endif // HELIX_PLATFORM_ESP32

void post_daemon_frame(const DaemonEndpoint& endpoint, const DaemonAddress& bay,
                       std::string payload, const DaemonJobSubmitter& submit,
                       DaemonFrameSender send) {
    const auto slot = bay_slot(bay);
    const uint64_t sequence = slot ? bay_order(*slot).newest.fetch_add(1) + 1 : 0;

    submit([endpoint, slot, sequence, payload = std::move(payload), send = std::move(send)] {
        if (!slot) {
            send_and_log(endpoint, payload, send);
            return;
        }
        BayOrder& order = bay_order(*slot);
        // Holding the lock across check and send lets an older notice that already
        // passed its check finish before a newer one starts.
        std::lock_guard<std::mutex> lock(order.send_lock);
        if (order.newest.load() != sequence) {
            spdlog::debug("{} daemon slot notice to {}:{}: superseded by a newer edit, dropped",
                          kLogTag, endpoint.host, endpoint.port);
            return;
        }
        send_and_log(endpoint, payload, send);
    });
}

void post_daemon_frame(const DaemonEndpoint& endpoint, const DaemonAddress& bay,
                       std::string payload) {
    post_daemon_frame(
        endpoint, bay, std::move(payload),
        [](std::function<void()> job) {
            // A pool that is not running drops the notice.
            (void)helix::http::HttpExecutor::fast().submit(std::move(job));
        },
        [](const DaemonEndpoint& ep, const std::string& body) {
            return send_daemon_frame(ep, body);
        });
}

} // namespace helix::cfs
