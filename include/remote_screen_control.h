// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/// A press held this long with no further event is released: a browser that went
/// away mid-drag must not leave the screen pressed.
constexpr int64_t kTouchStaleMs = 3000;
/// How long after the last accepted touch the screen shows that a browser is driving it.
constexpr int64_t kRemoteControlActiveMs = 10000;
/// Wrong pairing codes allowed per kPairWindowMs before requests are refused.
constexpr int kPairAttemptsPerWindow = 5;
constexpr int64_t kPairWindowMs = 60000;
/// Cumulative wrong codes after which the code itself changes.
constexpr int kPairFailuresBeforeRotate = 50;
/// Browsers remembered at once; the least recently used is forgotten first.
constexpr size_t kMaxPairedBrowsers = 8;
/// Header a paired browser presents its token in.
constexpr const char* kPairHeaderName = "X-Helix-Pair";
/// The largest request body the screen server reads. The router's header stage
/// refuses anything larger (request_body_allowed) before libhv stores a byte of it:
/// the connection gets a 413, or is closed when the body has not arrived with the
/// headers.
constexpr size_t kMaxRequestBodyBytes = 32 * 1024;
/// The ceiling at the header stage for a Web Setup upload route, which streams its
/// body to a file and holds none of it in memory; each route checks its own,
/// smaller limit before it accepts a byte.
constexpr size_t kMaxUploadBytes = 1024 * 1024;

/// The Web Setup upload routes, each a POST whose body streams to a file.
constexpr const char* kSoundUploadPath = "/setup/api/upload/sound";
constexpr const char* kIconUploadPath = "/setup/api/upload/icon";

/// Whether a request is one of the upload routes: a POST to exactly one of their
/// paths. Only these may carry a body over kMaxRequestBodyBytes; any other method or
/// path, under /setup/api/upload/ or not, keeps the small cap, since libhv buffers a
/// body that no state handler takes.
bool is_setup_upload_route(bool is_post, const std::string& path);

/// Whether @p name may go into a Content-Disposition header as a quoted filename: 1 to 255
/// printable ASCII characters with no '"' or '\\', so it can neither end the quoted
/// string nor start another header line.
bool is_safe_attachment_name(const std::string& name);

/// Whether a request's body may be read, judged from its headers alone, whatever
/// the method or route: a chunked body, or a stated Content-Length over
/// @p max_bytes, is refused. A POST must also state its length; any other method
/// may omit it (no body).
bool request_body_allowed(bool is_post, const std::string& content_length,
                          const std::string& transfer_encoding,
                          size_t max_bytes = kMaxRequestBodyBytes);

/// One pointer event from the control page, in served-image pixels, which are the
/// display's logical coordinates.
struct TouchEvent {
    enum class Type { Down, Move, Up };
    Type type = Type::Down;
    int32_t x = 0;
    int32_t y = 0;
};

/// Parse `{"type":"down|move|up","x":int,"y":int}`. nullopt for anything else,
/// including a point outside the @p img_w x @p img_h image.
std::optional<TouchEvent> parse_touch_body(const std::string& body, int img_w, int img_h);

enum class TouchGate {
    Allowed,
    ControlOff,     ///< 403
    BadContentType, ///< 403: only application/json, which a cross-site form cannot send
    MissingHeader,  ///< 403: X-Helix-Touch: 1, which forces a CORS preflight we never answer
    OriginMismatch, ///< 403
    NotPaired,      ///< 401: facing the LAN without a paired browser's token
    HostNotAllowed, ///< 403: pairing is off and Host is not the printer's own address
};

/// Whether a request facing the LAN counts as paired for control.
enum class TouchPairing {
    Paired,         ///< a paired browser's token, or pairing off and a direct address
    NotPaired,      ///< pairing on and no paired browser's token
    HostNotAllowed, ///< pairing off, no token, and Host is a name this device does not own
};

/// Reason string sent in a HostNotAllowed refusal and in `GET info`.
constexpr const char* kHostNotAllowedReason = "host_not_allowed";

/// Whether @p host (a Host header, port optional) addresses this device directly: an
/// IPv4 literal, a bracketed IPv6 literal, `localhost`, or `<first label of
/// device_hostname>.local`; case-insensitive, a trailing dot allowed. The bare host name
/// is refused: a single label (`raspberrypi`) resolves through search domains, LLMNR or
/// NBNS, which an attacker on those paths can answer. A DNS-rebinding page sends its own
/// domain as Host and can never send one of the accepted forms.
bool host_addresses_device(const std::string& host, const std::string& device_hostname);

/// Pairing for a request facing the LAN (prestonbrown/helixscreen#2231). A paired
/// browser's token always counts. With @p pairing_required off, a request without one
/// counts only when its Host addresses the device directly: pairing is what stops DNS
/// rebinding, so the Host check takes its place. Forwarding headers never feed it: a
/// rebound page is same-origin and may set them.
TouchPairing touch_pairing(bool pairing_required, bool token_paired, const std::string& host,
                           const std::string& device_hostname);

/// The host a reverse proxy in front of the installer's nginx route says the browser
/// addressed: the first `X-Forwarded-Host` entry, else the `host=` of the first
/// `Forwarded` element. Empty unless @p behind_nginx: only then does every request arrive
/// through that route (the server binds 127.0.0.1), which passes the client's headers on
/// unchanged. A server facing the LAN takes these headers from anyone, so it ignores them.
std::string trusted_forwarded_host(bool behind_nginx, const std::string& x_forwarded_host,
                                   const std::string& forwarded);

/// Whether a touch POST may drive the screen. Pure. @p origin may be empty (a
/// same-origin request from some browsers); when present its host:port must be
/// @p host or a non-empty @p forwarded_host (from trusted_forwarded_host). @p pairing
/// (from touch_pairing) is consulted only when @p require_paired: touch and the setup API
/// ask it in both modes, pairing itself does not.
TouchGate check_touch_request(bool control_allowed, bool require_paired,
                              const std::string& content_type, const std::string& x_helix_touch,
                              const std::string& origin, const std::string& host,
                              const std::string& forwarded_host, TouchPairing pairing);

/**
 * @brief Pairing for a screen server that faces the LAN.
 *
 * The device shows a 6-digit code; a browser that sends it gets a random token
 * it keeps in its own storage and sends with every request. Thread-safe. Persistence goes through
 * @p persist, so the store itself touches no config.
 */
class PairingStore {
  public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    struct Persist {
        std::function<void(const std::string& code)> save_code;
        std::function<void(const std::vector<std::string>& tokens)> save_tokens;
    };
    enum class PairResult { Paired, WrongCode, RateLimited };

    /// An empty @p code is replaced by a generated one (and saved).
    PairingStore(std::string code, std::vector<std::string> tokens, Persist persist,
                 Clock clock = {});

    /// On Paired, @p token_out is the new browser token.
    PairResult try_pair(const std::string& code, std::string& token_out);
    bool is_paired(const std::string& token);
    /// Whether @p token is paired, without counting it as used.
    bool holds(const std::string& token) const;
    /// Forget one browser, persisted as forget_all() is; false when it was not paired.
    bool revoke(const std::string& token);
    /// Forget every browser and change the code.
    void forget_all();
    std::string code() const;
    /// Seconds until a rate-limited browser may try again (0 when not limited).
    int retry_after_seconds() const;

    /// Six digits from a CSPRNG, leading zeros kept.
    static std::string generate_code();
    /// 32 hex digits from a CSPRNG.
    static std::string generate_token();

  private:
    std::chrono::steady_clock::time_point now() const;
    void rotate_code_locked();

    mutable std::mutex mutex_;
    std::string code_;
    std::vector<std::string> tokens_; ///< Most recently used last.
    Persist persist_;
    Clock clock_;
    std::vector<std::chrono::steady_clock::time_point> recent_failures_;
    int total_failures_ = 0;
};

/// True while a browser touched the screen within kRemoteControlActiveMs of @p now.
bool remote_control_active(std::optional<std::chrono::steady_clock::time_point> last_touch,
                           std::chrono::steady_clock::time_point now);

/**
 * @brief Releases a press nobody finished.
 *
 * Fed every accepted touch; asked periodically whether a press has been held
 * past kTouchStaleMs with nothing following it.
 */
class TouchSession {
  public:
    /// Record an accepted touch. False for a move with nothing pressed (the stale press
    /// was already released), which must be dropped rather than start a new press.
    bool on_event(const TouchEvent& e, std::chrono::steady_clock::time_point now);
    /// The point to release at, once; nullopt while nothing is stale.
    std::optional<TouchEvent> take_stale_release(std::chrono::steady_clock::time_point now);
    /// When the last accepted touch arrived, for the remote-control indicator.
    std::optional<std::chrono::steady_clock::time_point> last_event() const;
    /// Forget everything: the server stopped, so no earlier touch is still in progress.
    void reset();

  private:
    mutable std::mutex mutex_;
    bool pressed_ = false;
    TouchEvent last_{};
    std::optional<std::chrono::steady_clock::time_point> last_at_;
};

} // namespace helix
