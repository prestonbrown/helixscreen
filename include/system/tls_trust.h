// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "hv/HttpMessage.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/// Certificate verification for the app's own internet endpoints.
///
/// Only requests to our servers verify: the update manifest, release downloads and
/// changelog, telemetry, crash reports and debug bundle uploads. They go through
/// trusted_request() / trusted_download(). Every other libhv request (Moonraker,
/// cameras, Spoolman, IPP, plugins, anything the user typed) keeps libhv's unverified
/// default, because self-signed certificates are normal on printer LANs.
namespace helix::tls {

/// Where the CA certificates live. Both empty means no store was found.
struct CaStore {
    std::string file;
    std::string dir;
    bool empty() const {
        return file.empty() && dir.empty();
    }
};

/// Resolves the CA store: a readable $SSL_CERT_FILE / $SSL_CERT_DIR first, then the
/// non-empty `bundled_file`, then the first readable entry of `system_files`.
CaStore find_ca_store(const std::vector<std::string>& system_files,
                      const std::string& bundled_file);

/// find_ca_store() over the certs/ca-certificates.crt shipped next to the install,
/// then the usual system bundle paths.
CaStore find_ca_store();

/// A client SSL_CTX (as libhv's hssl_ctx_t) that verifies the server's chain against
/// `store` and its name against the host being connected to. Never null when OpenSSL
/// is built in: a store that fails to load leaves the context with no trust anchors,
/// so every handshake fails instead of passing unverified. Null without OpenSSL.
void* make_client_ctx(const CaStore& store);

/// The stage a request or download failed at.
enum class FailureKind {
    None,
    Http,         ///< a response arrived with a status other than 200
    TlsCert,      ///< the chain or the host name failed verification
    TlsHandshake, ///< the TLS handshake failed for any other reason
    Dns,          ///< the host name did not resolve
    Connect,      ///< the TCP connection was refused or unreachable
    Timeout,      ///< the connection or the whole request ran out of time
    Transfer,     ///< the connection failed after the request was sent
    NoResponse,   ///< the connection closed before a status line arrived
    ShortBody,    ///< the body ended before its Content-Length
    EmptyBody,    ///< a 200 response with no body at all
    TooLarge,     ///< the body is larger than the request's limit
    Redirect,     ///< a redirect that downgrades to http, or too many of them
    FileOpen,     ///< the staging file could not be created
    FileWrite,    ///< writing the staging file failed (ENOSPC, EIO)
    FileRename,   ///< the finished file could not be moved into place
};

/// A fixed lowercase token for `kind` ("tls_cert", "short_body"); empty for None.
const char* failure_kind_name(FailureKind kind);

/// Why a trusted_request() or trusted_download() came back empty.
struct TransferFailure {
    FailureKind kind = FailureKind::None;
    /// Status of the last response, -1 when none arrived.
    int http_status = -1;
    /// TlsCert: the X509_V_ERR_* code. Connect, Transfer, File*: the errno.
    /// Otherwise libhv's return code, or 0.
    int code = 0;
    /// Host of the request that failed, after any redirects. Raw: may name any host.
    std::string host;
};

/// The body limit of a request that keeps its whole body, however large.
constexpr size_t kNoBodyLimit = SIZE_MAX;

/// requests::request() for one of our own endpoints: the server certificate is
/// verified, and redirects are followed on the same verifying context. Null on any
/// transport or verification failure, with the reason in `failure` when given. With
/// no CA store on the device it logs one warning and sends unverified; once a store
/// has been found, a context that cannot be built fails the request instead.
///
/// A response body over `max_body_bytes` is never held: a Content-Length or chunk size
/// that declares more is refused before its body is read, and a body that grows past
/// the limit ends the transfer. Either returns null with FailureKind::TooLarge. A
/// limited request streams its body through `req->http_cb`, so it sets none of its own.
HttpResponsePtr trusted_request(const HttpRequestPtr& req, TransferFailure* failure = nullptr,
                                size_t max_body_bytes = kNoBodyLimit);

/// Keeps the verifying context alive for a flow of several requests (an update check,
/// a download with a mirror to fall back on), so the CA store loads once for all of
/// them instead of once per request. Any thread; the context goes with the last holder.
class TrustSession {
  public:
    TrustSession();
    TrustSession(const TrustSession&) = delete;
    TrustSession& operator=(const TrustSession&) = delete;

  private:
    std::shared_ptr<void> lease_;
};

/// How long a trusted_download() response may go without a byte before it fails.
constexpr int kDownloadIdleTimeoutMs = 60 * 1000;

/// Stops a trusted_download() from another thread: the transfer ends within about a
/// second of cancel(), even while the server sends nothing.
class TransferCancel {
  public:
    void cancel();
    bool cancelled() const;

    /// trusted_download()'s own: binds the request it sends, false when already cancelled.
    bool attach(HttpRequest* req);
    void detach();

  private:
    mutable std::mutex mutex_;
    HttpRequest* req_ = nullptr;
    bool cancelled_ = false;
};

/// requests::downloadFile() over trusted_request(). 0 on failure, with the reason in
/// `failure` when given. A response that sends nothing for kDownloadIdleTimeoutMs fails
/// as FailureKind::Timeout, and @p cancel, when given, stops it from another thread.
size_t trusted_download(const std::string& url, const std::string& path,
                        const std::function<void(size_t received, size_t total)>& progress,
                        TransferFailure* failure = nullptr, TransferCancel* cancel = nullptr);

namespace detail {
/// One verifying context shared by the requests in flight, freed when the last of them
/// drops its lease and built again by the next acquire(). Safe from any thread.
class SharedCtx {
  public:
    /// What the factory made: the context, null on failure, and whether it found a
    /// CA store to build it from.
    struct Built {
        void* ctx = nullptr;
        bool have_store = false;
    };
    using Factory = std::function<Built()>;
    explicit SharedCtx(Factory build);

    struct Lease {
        std::shared_ptr<void> ctx;
        /// No context, though a CA store has been found before: a request must fail
        /// rather than go out unverified.
        bool refused = false;
    };

    /// The live context, or a new one from the factory.
    Lease acquire();
    /// How many contexts the factory has built.
    int builds() const;

  private:
    mutable std::mutex mutex_;
    Factory build_;
    std::weak_ptr<void> live_;
    int builds_ = 0;
    bool store_seen_ = false;
};

/// trusted_request() on a context from @p shared. A refused lease fails the request as
/// FailureKind::TlsHandshake without sending it.
HttpResponsePtr trusted_request(const HttpRequestPtr& req, SharedCtx& shared,
                                TransferFailure* failure = nullptr,
                                size_t max_body_bytes = kNoBodyLimit);

/// How many verifying contexts trusted_request() / trusted_download() have built.
int trusted_ctx_builds();

/// `location` from a redirect response, resolved against the URL that returned it.
std::string resolve_location(const std::string& current_url, const std::string& location);

/// What the verifying context saw of one send's TLS handshake.
struct SendTrace {
    bool handshake_started = false;
    bool handshake_done = false;
    int cert_error = 0; ///< X509_V_ERR_* the verify callback rejected with, 0 if none
};

/// The stage a failed hv::HttpClient::send() stopped at, from its return code `rc`
/// (negative for a connect-stage failure, positive for one after it), what the
/// handshake trace saw, and whether the host resolves now.
TransferFailure classify_send_failure(int rc, const SendTrace& trace, bool host_resolves);

/// trusted_request() with an explicit context, for tests. @p recv_idle_timeout_ms fails a
/// response that goes that long without a byte (0: only the request's own timeout).
HttpResponsePtr trusted_request(const HttpRequestPtr& req, void* ssl_ctx,
                                TransferFailure* failure = nullptr,
                                size_t max_body_bytes = kNoBodyLimit, int recv_idle_timeout_ms = 0);

/// trusted_download() with an explicit context, for tests. @p retry_delay_ms is
/// how long libhv waits before re-sending a request whose connection dropped.
size_t trusted_download(const std::string& url, const std::string& path,
                        const std::function<void(size_t received, size_t total)>& progress,
                        void* ssl_ctx, TransferFailure* failure,
                        uint32_t retry_delay_ms = DEFAULT_HTTP_FAIL_RETRY_DELAY,
                        TransferCancel* cancel = nullptr,
                        int idle_timeout_ms = kDownloadIdleTimeoutMs);
} // namespace detail

} // namespace helix::tls
