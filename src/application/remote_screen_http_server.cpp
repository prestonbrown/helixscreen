// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "remote_screen_http_server.h"

#include "core/http_executor.h"
#include "core/text_io.h"
#include "helix_thread.h"
#include "http_listen_socket.h"
#include "hv/EventLoop.h"
#include "hv/HttpServer.h"
#include "json_utils.h"
#include "remote_screen_server_sink.h"
#include "web_setup_layout.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "hv/json.hpp"

namespace helix {

namespace {
/// Open MJPEG streams served at once; each costs a socket and a write per frame.
constexpr size_t kMaxStreams = 4;
/// Web Setup downloads served at once; each holds one piece in memory.
constexpr size_t kMaxDownloads = 2;
/// Connections the server holds open at once. Each may have a body of up to its
/// header-stage cap in flight, so this bounds what a flood of them can pin in memory.
constexpr uint32_t kMaxConnections = 24;
constexpr const char* kStreamBoundary = "helixframe";

/// Shared with every download's worker task, which can outlive the server: once
/// `stopping` is set (under the mutex) no task posts to a loop again, so nothing
/// reaches a loop server.stop() is about to free.
struct DownloadGate {
    std::mutex mutex;
    bool stopping = false;
    /// The loop that took the first download: stop() closes the open downloads
    /// there. Valid until server.stop(), like the stream loop.
    hv::EventLoop* loop = nullptr;
};

/// One download in flight. Only its source and the flags are touched off the loop.
struct Download {
    std::shared_ptr<SetupDownload> source;
    std::shared_ptr<DownloadGate> gate;
    hv::EventLoop* loop = nullptr;
    HttpResponseWriterPtr writer; ///< event loop thread only
    /// Whether the browser that asked is still paired: checked before each piece, so
    /// Forget Paired Browsers or an unpair ends a download in flight.
    std::function<bool()> still_allowed;
    /// The client went away or the server is stopping: the worker stops asking the source.
    std::atomic<bool> cancelled{false};
    bool awaiting_drain = false; ///< event loop thread only
    bool finished = false;       ///< event loop thread only
};

void write_download(const std::shared_ptr<Download>& dl, std::string piece,
                    SetupDownload::Piece kind);

/// Any thread: asks a worker for the download's next piece.
void pull_download(const std::shared_ptr<Download>& dl) {
    http::HttpExecutor::fast().submit([dl] {
        if (dl->cancelled.load()) {
            return;
        }
        std::string piece;
        if (dl->still_allowed && !dl->still_allowed()) {
            std::lock_guard<std::mutex> lock(dl->gate->mutex);
            if (!dl->gate->stopping) {
                dl->loop->queueInLoop(
                    [dl] { write_download(dl, std::string(), SetupDownload::Piece::Failed); });
            }
            return;
        }
        const SetupDownload::Piece kind = dl->source->next(piece);
        std::lock_guard<std::mutex> lock(dl->gate->mutex);
        if (dl->gate->stopping) {
            return;
        }
        dl->loop->queueInLoop([dl, piece = std::move(piece), kind]() mutable {
            write_download(dl, std::move(piece), kind);
        });
    });
}

/// Event loop thread only: writes one piece and, once the socket takes it, asks for the next.
void write_download(const std::shared_ptr<Download>& dl, std::string piece,
                    SetupDownload::Piece kind) {
    auto& writer = *dl->writer;
    if (dl->finished || !writer.isConnected()) {
        dl->cancelled.store(true);
        dl->finished = true;
        return;
    }
    if (kind == SetupDownload::Piece::Failed) {
        spdlog::warn("[RemoteScreen] Web Setup download failed part-way; connection closed");
        dl->finished = true;
        writer.close();
        return;
    }
    if (kind == SetupDownload::Piece::Done) {
        if (!piece.empty()) {
            writer.WriteChunked(piece.data(), static_cast<int>(piece.size()));
        }
        dl->finished = true;
        writer.End();
        // The response said Connection: close, and the connection reads no more
        // requests (stopRead): close it whatever keep-alive the request asked for.
        writer.close(true);
        return;
    }
    if (piece.empty()) {
        pull_download(dl);
        return;
    }
    // Set before the write: the socket may take it at once and call onwrite inside it.
    dl->awaiting_drain = true;
    writer.WriteChunked(piece.data(), static_cast<int>(piece.size()));
    if (dl->awaiting_drain && writer.isWriteComplete()) {
        dl->awaiting_drain = false;
        pull_download(dl);
    }
}

/// Event loop thread only: answers an upload at once with @p status (and @p body) and
/// closes the connection, so whatever of the body is still coming is never read.
void answer_and_close(const HttpContextPtr& ctx, int status, const std::string& body) {
    auto& w = *ctx->writer;
    w.Begin();
    w.WriteStatus(static_cast<http_status>(status));
    w.WriteHeader("Cache-Control", "no-store");
    w.WriteHeader("Connection", "close");
    if (!body.empty()) {
        w.WriteHeader("Content-Type", "application/json");
    }
    w.WriteHeader("Content-Length", std::to_string(body.size()));
    w.EndHeaders();
    if (!body.empty()) {
        w.WriteBody(body);
    }
    w.close(true);
}

/// Event loop thread only: answers with @p reply's download on @p ctx and starts pulling
/// it, or 503 when too many are open or the server is stopping.
int start_download(std::vector<std::shared_ptr<Download>>& downloads,
                   const std::shared_ptr<DownloadGate>& gate, const HttpContextPtr& ctx,
                   SetupReply reply, std::function<bool()> still_allowed) {
    downloads.erase(std::remove_if(downloads.begin(), downloads.end(),
                                   [](const std::shared_ptr<Download>& d) {
                                       return d->finished || !d->writer->isConnected();
                                   }),
                    downloads.end());
    hv::EventLoop* const here = currentThreadEventLoop;
    bool refuse = here == nullptr || downloads.size() >= kMaxDownloads;
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        refuse = refuse || gate->stopping;
        if (!refuse && !gate->loop) {
            gate->loop = here;
        }
        refuse = refuse || here != gate->loop;
    }
    if (refuse) {
        ctx->response->headers["Retry-After"] = "1";
        return static_cast<int>(HTTP_STATUS_SERVICE_UNAVAILABLE);
    }

    auto dl = std::make_shared<Download>();
    dl->source = std::move(reply.download);
    dl->gate = gate;
    dl->loop = here;
    dl->writer = ctx->writer;
    dl->still_allowed = std::move(still_allowed);
    downloads.push_back(dl);
    // The connection serves this one response: a request pipelined behind it would
    // reset the writer mid-stream, so nothing more is read from it.
    dl->writer->stopRead();

    const std::weak_ptr<Download> weak = dl;
    dl->writer->onclose = [weak] {
        if (auto d = weak.lock()) {
            d->cancelled.store(true);
            d->finished = true;
        }
    };
    // Called after each write the socket takes; the next piece is asked for once
    // nothing of the last one is left in the write buffer.
    dl->writer->onwrite = [weak](hv::Buffer*) {
        auto d = weak.lock();
        if (d && d->awaiting_drain && d->writer->isWriteComplete()) {
            d->awaiting_drain = false;
            pull_download(d);
        }
    };

    auto& writer = *dl->writer;
    writer.Begin();
    writer.WriteStatus(HTTP_STATUS_OK);
    writer.WriteHeader("Content-Type", reply.content_type.empty() ? "application/octet-stream"
                                                                  : reply.content_type);
    writer.WriteHeader("Cache-Control", "no-store");
    writer.WriteHeader("X-Content-Type-Options", "nosniff");
    if (is_safe_attachment_name(reply.filename)) {
        writer.WriteHeader("Content-Disposition",
                           "attachment; filename=\"" + reply.filename + "\"");
    } else if (!reply.filename.empty()) {
        writer.WriteHeader("Content-Disposition", "attachment");
    }
    // One response per connection: the writer outlives this handler, and a second
    // request on the same connection would reuse it.
    writer.WriteHeader("Connection", "close");
    writer.EndHeaders("Transfer-Encoding", "chunked");
    pull_download(dl);
    return static_cast<int>(HTTP_STATUS_UNFINISHED);
}

/// The host a proxy in front of the nginx route forwarded, for the Origin check.
std::string forwarded_host(bool lan_mode, HttpRequest* req) {
    return trusted_forwarded_host(!lan_mode, req->GetHeader("X-Forwarded-Host"),
                                  req->GetHeader("Forwarded"));
}

/// @p path as the response body, or 404 when it cannot be read.
int serve_file(HttpResponse* resp, const std::string& path, const char* content_type,
               const char* cache_control) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        resp->content_type = TEXT_PLAIN;
        resp->body = "not found\n";
        return static_cast<int>(HTTP_STATUS_NOT_FOUND);
    }
    resp->headers["Content-Type"] = content_type;
    resp->headers["Cache-Control"] = cache_control;
    resp->body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return static_cast<int>(HTTP_STATUS_OK);
}
} // namespace

struct ScreenHttpServer::Impl {
    hv::HttpService router;
    hv::HttpServer server;

    /// Every open stream.mjpg. One thread encodes the frames and posts each to the
    /// server's event loop; every writer call (state reads, writes, close) runs on
    /// that loop, because libhv's channel is not safe to touch from another thread.
    struct Stream {
        HttpResponseWriterPtr writer;
        uint64_t sent_generation = 0;
        bool sent_any = false;
    };
    std::vector<Stream> streams; ///< event loop thread only

    /// Under streams_mutex: what the encoding thread needs to know about the loop's streams.
    std::mutex streams_mutex;
    std::condition_variable streams_cv;
    size_t stream_count = 0;
    bool stopping = false;
    /// The loop that serves stream.mjpg, recorded by its first request: frames and
    /// closes go to this loop, and a stream on any other loop is refused. It stays
    /// valid until server.stop() frees the loops, after every post to it.
    hv::EventLoop* stream_loop = nullptr;

    /// A frame posted to the loop and not yet written: the next one waits rather than queue.
    std::atomic<bool> delivery_pending{false};
    std::thread stream_thread;

    std::shared_ptr<DownloadGate> download_gate = std::make_shared<DownloadGate>();
    std::vector<std::shared_ptr<Download>> downloads; ///< event loop thread only

    /// The upload in progress, keyed by its request's context. Event loop thread only;
    /// destroying an unfinished one removes what it wrote.
    struct Upload {
        std::shared_ptr<SetupUpload> sink;
        size_t declared = 0;
        size_t received = 0;
        bool failed = false;
        /// The browser's pair token: a body piece that arrives after it was unpaired
        /// (Forget Paired Browsers, too many wrong PINs) ends the upload.
        std::string token;
        uint64_t id = 0; ///< Tells this upload's deadline from a later one's
    };
    std::map<const hv::HttpContext*, Upload> uploads;
    uint64_t next_upload_id = 1;
};

bool snapshot_not_modified(std::string_view if_none_match, std::string_view etag) {
    if (etag.empty() || if_none_match.size() > kMaxIfNoneMatchBytes) {
        return false;
    }
    size_t pos = 0;
    while (pos <= if_none_match.size()) {
        size_t end = if_none_match.find(',', pos);
        if (end == std::string_view::npos) {
            end = if_none_match.size();
        }
        std::string_view entry = if_none_match.substr(pos, end - pos);
        while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t')) {
            entry.remove_prefix(1);
        }
        while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t')) {
            entry.remove_suffix(1);
        }
        if (entry.size() > 2 && entry.substr(0, 2) == "W/") {
            entry.remove_prefix(2);
        }
        if (entry == etag) {
            return true;
        }
        pos = end + 1;
    }
    return false;
}

std::optional<usage::Action> setup_route_usage_action(SetupRoute route) {
    switch (route) {
    case SetupRoute::ApplyLayout:
        return usage::Action::WebSetupLayoutApplied;
    case SetupRoute::ApplySettings:
        return usage::Action::WebSetupSettingsApplied;
    case SetupRoute::ApplyMaterials:
        return usage::Action::WebSetupMaterialsApplied;
    case SetupRoute::SaveTheme:
        return usage::Action::WebSetupThemeSaved;
    case SetupRoute::ApplyZOffset:
        return usage::Action::WebSetupZOffsetApplied;
    case SetupRoute::ApplyDevices:
        return usage::Action::WebSetupDevicesApplied;
    case SetupRoute::ApplyLeds:
        return usage::Action::WebSetupLedsApplied;
    case SetupRoute::ApplyLabels:
        return usage::Action::WebSetupLabelsApplied;
    default:
        return std::nullopt;
    }
}

bool setup_route_changes_state(SetupRoute route) {
    switch (route) {
    case SetupRoute::GetLayout:
    case SetupRoute::GetSettings:
    case SetupRoute::GetLog:
    case SetupRoute::DownloadLog:
    case SetupRoute::GetBundle:
    case SetupRoute::DownloadBundle:
    case SetupRoute::GetPlugins:
    case SetupRoute::GetPluginLog:
    case SetupRoute::GetSounds:
    case SetupRoute::DownloadSound:
    case SetupRoute::GetIcons:
    case SetupRoute::DownloadIcon:
    case SetupRoute::GetHistory:
    case SetupRoute::GetMaterials:
    case SetupRoute::GetThemes:
    case SetupRoute::GetZOffset:
    case SetupRoute::GetDevices:
    case SetupRoute::GetLeds:
    case SetupRoute::GetLabels:
        return false;
    case SetupRoute::ApplyLayout:
    case SetupRoute::RevertLayout:
    case SetupRoute::ApplySettings:
    case SetupRoute::RevertSettings:
    case SetupRoute::Unlock:
    case SetupRoute::StartBundle:
    case SetupRoute::SendBundle:
    case SetupRoute::EnablePlugin:
    case SetupRoute::DisablePlugin:
    case SetupRoute::SetPluginSetting:
    case SetupRoute::UploadSound:
    case SetupRoute::DeleteSound:
    case SetupRoute::UploadIcon:
    case SetupRoute::DeleteIcon:
    case SetupRoute::RevertIcons:
    case SetupRoute::ApplyMaterials:
    case SetupRoute::RevertMaterials:
    case SetupRoute::SaveTheme:
    case SetupRoute::RevertTheme:
    case SetupRoute::ApplyZOffset:
    case SetupRoute::RevertZOffset:
    case SetupRoute::ApplyDevices:
    case SetupRoute::RevertDevices:
    case SetupRoute::ApplyLeds:
    case SetupRoute::RevertLeds:
    case SetupRoute::ApplyLabels:
    case SetupRoute::RevertLabels:
    case SetupRoute::Count:
        break;
    }
    return true;
}

ScreenHttpServer::ScreenHttpServer(std::shared_ptr<ScreenFrameStore> store, ScreenServerHooks hooks)
    : store_(std::move(store)), hooks_(std::move(hooks)) {}

ScreenHttpServer::~ScreenHttpServer() {
    stop();
}

bool ScreenHttpServer::start(const ScreenServerConfig& cfg) {
    if (impl_) {
        return true;
    }
    cfg_ = cfg;
    control_allowed_.store(cfg.control_allowed);
    pairing_required_.store(cfg.pairing_required);
    const SnapshotRateCap cap = snapshot_rate_cap(remote_screen_host_is_constrained());

    int port = 0;
    const int fd = bind_tcp_listener(cfg.bind_host.c_str(), cfg.port, &port);
    if (fd < 0) {
        spdlog::warn("[RemoteScreen] Cannot listen on {}:{} - screen server not started",
                     cfg.bind_host, cfg.port);
        return false;
    }

    auto impl = std::make_unique<Impl>();

    // At the headers, before libhv reads the body: an error status set here makes its
    // parser skip every HP_BODY callback (HttpHandler::Init's http_cb), so an oversized
    // body is never stored, on any route.
    impl->router.headerHandler = [](HttpRequest* req, HttpResponse*) {
        // Upload routes stream their body to a file, so they get a larger ceiling here;
        // each checks its own limit before it accepts a byte.
        // The raw path cut at '?', the exact string the router matches: Path() is
        // percent-decoded and cut at '#', so "%73ound" or "sound#x" would pass as
        // the upload route here and then match no handler, and libhv would buffer
        // the body before any auth.
        const size_t cap = is_setup_upload_route(req->method == HTTP_POST,
                                                 req->path.substr(0, req->path.find('?')))
                               ? kMaxUploadBytes
                               : kMaxRequestBodyBytes;
        if (request_body_allowed(req->method == HTTP_POST, req->GetHeader("Content-Length"),
                                 req->GetHeader("Transfer-Encoding"), cap)) {
            return static_cast<int>(HTTP_STATUS_NEXT);
        }
        spdlog::debug("[RemoteScreen] request body refused at the headers");
        return static_cast<int>(HTTP_STATUS_PAYLOAD_TOO_LARGE);
    };

    impl->router.GET("/snapshot.jpg", [this, cap](HttpRequest* req, HttpResponse* resp) {
        if (req->GetParam(kViewerPageParam) == "1") {
            store_->note_page_view();
        }
        const uint64_t full = store_->full_generation();
        if (store_->note_request() == ScreenFrameStore::Need::FullRedraw) {
            if (hooks_.request_full_redraw) {
                hooks_.request_full_redraw();
            }
            store_->wait_for_full_refresh_after(full, std::chrono::milliseconds(kFirstFrameWaitMs));
        }
        const bool printing = hooks_.is_printing && hooks_.is_printing();
        const auto snap = store_->snapshot(printing, cap);
        resp->headers["Cache-Control"] = "no-store";
        if (!snap) {
            resp->headers["Retry-After"] = "1";
            return static_cast<int>(HTTP_STATUS_SERVICE_UNAVAILABLE);
        }
        // Lets a page that polls ignore a frame older than one it already shows.
        resp->headers["X-Frame-Generation"] = std::to_string(snap->generation);
        // The tag names the exact bytes below, so a 304 is sent only to a client that
        // already holds them: it learns nothing a 200 would not have shown it.
        resp->headers["ETag"] = snap->etag;
        if (snapshot_not_modified(req->GetHeader("If-None-Match"), snap->etag)) {
            return static_cast<int>(HTTP_STATUS_NOT_MODIFIED);
        }
        resp->content_type = IMAGE_JPEG;
        resp->body.assign(reinterpret_cast<const char*>(snap->jpeg->data()), snap->jpeg->size());
        return static_cast<int>(HTTP_STATUS_OK);
    });

    // Runs on the event loop, like every other touch of a stream's writer.
    impl->router.GET("/stream.mjpg", [raw = impl.get()](const HttpContextPtr& ctx) {
        prune_closed_streams(raw);
        hv::EventLoop* const here = currentThreadEventLoop;
        bool refuse = false;
        {
            std::lock_guard<std::mutex> lock(raw->streams_mutex);
            if (!raw->stream_loop) {
                raw->stream_loop = here;
            }
            if (here == nullptr || here != raw->stream_loop) {
                spdlog::error("[RemoteScreen] stream.mjpg served off the stream loop; refused");
                refuse = true;
            }
            refuse = refuse || raw->stopping || raw->streams.size() >= kMaxStreams;
        }
        if (refuse) {
            ctx->writer->Begin();
            ctx->writer->WriteStatus(HTTP_STATUS_SERVICE_UNAVAILABLE);
            ctx->writer->WriteHeader("Retry-After", "1");
            ctx->writer->End();
            return static_cast<int>(HTTP_STATUS_UNFINISHED);
        }
        ctx->writer->Begin();
        ctx->writer->WriteStatus(HTTP_STATUS_OK);
        ctx->writer->WriteHeader(
            "Content-Type", std::string("multipart/x-mixed-replace; boundary=") + kStreamBoundary);
        ctx->writer->WriteHeader("Cache-Control", "no-store");
        ctx->writer->EndHeaders();
        // A still screen writes nothing to the stream; the idle timeout must not end it.
        ctx->writer->setKeepaliveTimeout(0);
        raw->streams.push_back({ctx->writer});
        publish_stream_count(raw);
        return static_cast<int>(HTTP_STATUS_UNFINISHED);
    });

    impl->router.GET("/info", [this](HttpRequest* req, HttpResponse* resp) {
        const auto [w, h] = store_->frame_size();
        const TouchPairing pairing = request_pairing(req);
        nlohmann::json j = {{"w", w},
                            {"h", h},
                            {"control", control_allowed_.load()},
                            {"paired", pairing == TouchPairing::Paired}};
        if (pairing == TouchPairing::HostNotAllowed) {
            j["reason"] = kHostNotAllowedReason;
        }
        resp->headers["Cache-Control"] = "no-store";
        resp->content_type = APPLICATION_JSON;
        resp->body = json_util::safe_dump(j);
        return static_cast<int>(HTTP_STATUS_OK);
    });

    impl->router.POST("/touch", [this](HttpRequest* req, HttpResponse* resp) {
        // A paired browser in both modes (prestonbrown/helixscreen#2233).
        const TouchGate gate = check_touch_request(
            control_allowed_.load(), true, req->GetHeader("Content-Type"),
            req->GetHeader("X-Helix-Touch"), req->GetHeader("Origin"), req->GetHeader("Host"),
            forwarded_host(cfg_.lan_mode, req), request_pairing(req));
        if (gate == TouchGate::HostNotAllowed) {
            spdlog::debug("[RemoteScreen] touch refused: Host {} is not this device's address",
                          req->GetHeader("Host"));
            resp->content_type = APPLICATION_JSON;
            resp->body = json_util::safe_dump(nlohmann::json{
                {"reason", kHostNotAllowedReason},
                {"message", "Pairing is off on this printer, so it accepts control only from a "
                            "page opened by its IP address or <name>.local."}});
            return static_cast<int>(HTTP_STATUS_FORBIDDEN);
        }
        if (gate != TouchGate::Allowed) {
            spdlog::debug("[RemoteScreen] touch refused ({})", static_cast<int>(gate));
            return static_cast<int>(gate == TouchGate::NotPaired ? HTTP_STATUS_UNAUTHORIZED
                                                                 : HTTP_STATUS_FORBIDDEN);
        }
        const auto [w, h] = store_->frame_size();
        const auto event = parse_touch_body(req->body, w, h);
        if (!event) {
            return static_cast<int>(HTTP_STATUS_BAD_REQUEST);
        }
        store_->note_request();
        if (!hooks_.apply_touch || !hooks_.apply_touch(*event)) {
            resp->headers["Retry-After"] = "1";
            return static_cast<int>(HTTP_STATUS_SERVICE_UNAVAILABLE);
        }
        return static_cast<int>(HTTP_STATUS_NO_CONTENT);
    });

    impl->router.POST("/pair", [this](HttpRequest* req, HttpResponse* resp) {
        // The same cross-site rules as touch. Pairing works with control off: it
        // grants nothing by itself (touch still needs control), and Web Setup,
        // which is on whenever the server is, needs a paired browser.
        const TouchGate gate = check_touch_request(
            true, false, req->GetHeader("Content-Type"), req->GetHeader("X-Helix-Touch"),
            req->GetHeader("Origin"), req->GetHeader("Host"), forwarded_host(cfg_.lan_mode, req),
            TouchPairing::NotPaired);
        if (gate != TouchGate::Allowed || !hooks_.pairing) {
            return static_cast<int>(HTTP_STATUS_FORBIDDEN);
        }
        // Only while the code is on the display: a code guessed with the Screen
        // Sharing page closed pairs nothing.
        if (!hooks_.pair_code_shown || !hooks_.pair_code_shown()) {
            spdlog::debug("[RemoteScreen] pair refused: the code is not on the display");
            resp->content_type = APPLICATION_JSON;
            resp->body = R"({"reason":"code_not_shown"})";
            return static_cast<int>(HTTP_STATUS_FORBIDDEN);
        }
        const auto j = nlohmann::json::parse(req->body, nullptr, false);
        const auto code = j.is_object() ? j.find("code") : j.end();
        if (!j.is_object() || code == j.end() || !code->is_string()) {
            return static_cast<int>(HTTP_STATUS_BAD_REQUEST);
        }
        std::string token;
        switch (hooks_.pairing->try_pair(code->get<std::string>(), token)) {
        case PairingStore::PairResult::Paired:
            // The page keeps the token and sends it as kPairHeaderName: a cookie set
            // here never reaches a frame embedded by Mainsail on another host name.
            resp->headers["Cache-Control"] = "no-store";
            resp->content_type = APPLICATION_JSON;
            resp->body = json_util::safe_dump(nlohmann::json{{"paired", true}, {"token", token}});
            return static_cast<int>(HTTP_STATUS_OK);
        case PairingStore::PairResult::RateLimited:
            resp->headers["Retry-After"] = std::to_string(hooks_.pairing->retry_after_seconds());
            return static_cast<int>(HTTP_STATUS_TOO_MANY_REQUESTS);
        case PairingStore::PairResult::WrongCode:
            break;
        }
        return static_cast<int>(HTTP_STATUS_FORBIDDEN);
    });

    impl->router.GET("/", [this](HttpRequest*, HttpResponse* resp) {
        std::ifstream in(cfg_.page_path, std::ios::binary);
        if (!in) {
            resp->content_type = TEXT_PLAIN;
            resp->body = "screen page not installed\n";
            return static_cast<int>(HTTP_STATUS_NOT_FOUND);
        }
        resp->content_type = TEXT_HTML;
        resp->body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return static_cast<int>(HTTP_STATUS_OK);
    });

    // Relative links in the page resolve against "setup/", so the bare mount
    // point sends the browser there (relative too: nginx may have a prefix).
    impl->router.GET("/setup", [](HttpRequest*, HttpResponse* resp) {
        resp->headers["Location"] = "setup/";
        return static_cast<int>(HTTP_STATUS_FOUND);
    });
    impl->router.GET("/setup/", [this](HttpRequest*, HttpResponse* resp) {
        return serve_file(resp, cfg_.setup_dir + "/index.html",
                          web_setup::static_content_type("index.html"), "no-cache");
    });
    // One path segment: a name with a '/' never reaches this route. It also matches
    // "/setup/" (an empty name), and libhv keeps routes in an unordered map, so which
    // of the two answers depends on hashing: both serve the index.
    impl->router.GET("/setup/:file", [this](HttpRequest* req, HttpResponse* resp) {
        const std::string param = req->GetParam("file");
        const std::string name = param.empty() ? "index.html" : param;
        const char* type = web_setup::static_content_type(name);
        if (!type) {
            resp->content_type = TEXT_PLAIN;
            resp->body = "not found\n";
            return static_cast<int>(HTTP_STATUS_NOT_FOUND);
        }
        return serve_file(resp, cfg_.setup_dir + "/" + name, type, "no-cache");
    });
    // The app's icon set as one subset face (scripts/build_web_icon_font.py).
    impl->router.GET("/setup/fonts/icons.ttf", [this](HttpRequest*, HttpResponse* resp) {
        return serve_file(resp, cfg_.setup_dir + "/icons.ttf", "font/ttf", "no-cache");
    });

    struct ApiRoute {
        http_method method;
        const char* path;
        SetupRoute route;
    };
    static constexpr ApiRoute kApiRoutes[] = {
        {HTTP_GET, "/setup/api/layout", SetupRoute::GetLayout},
        {HTTP_POST, "/setup/api/layout", SetupRoute::ApplyLayout},
        {HTTP_POST, "/setup/api/layout/revert", SetupRoute::RevertLayout},
        {HTTP_GET, "/setup/api/settings", SetupRoute::GetSettings},
        {HTTP_POST, "/setup/api/settings", SetupRoute::ApplySettings},
        {HTTP_POST, "/setup/api/settings/revert", SetupRoute::RevertSettings},
        {HTTP_GET, "/setup/api/materials", SetupRoute::GetMaterials},
        {HTTP_POST, "/setup/api/materials", SetupRoute::ApplyMaterials},
        {HTTP_POST, "/setup/api/materials/revert", SetupRoute::RevertMaterials},
        {HTTP_GET, "/setup/api/themes", SetupRoute::GetThemes},
        {HTTP_POST, "/setup/api/themes", SetupRoute::SaveTheme},
        {HTTP_POST, "/setup/api/themes/revert", SetupRoute::RevertTheme},
        {HTTP_GET, "/setup/api/zoffset", SetupRoute::GetZOffset},
        {HTTP_POST, "/setup/api/zoffset", SetupRoute::ApplyZOffset},
        {HTTP_POST, "/setup/api/zoffset/revert", SetupRoute::RevertZOffset},
        {HTTP_GET, "/setup/api/devices", SetupRoute::GetDevices},
        {HTTP_POST, "/setup/api/devices", SetupRoute::ApplyDevices},
        {HTTP_POST, "/setup/api/devices/revert", SetupRoute::RevertDevices},
        {HTTP_GET, "/setup/api/leds", SetupRoute::GetLeds},
        {HTTP_POST, "/setup/api/leds", SetupRoute::ApplyLeds},
        {HTTP_POST, "/setup/api/leds/revert", SetupRoute::RevertLeds},
        {HTTP_GET, "/setup/api/labels", SetupRoute::GetLabels},
        {HTTP_POST, "/setup/api/labels", SetupRoute::ApplyLabels},
        {HTTP_POST, "/setup/api/labels/revert", SetupRoute::RevertLabels},
        {HTTP_POST, "/setup/api/unlock", SetupRoute::Unlock},
        {HTTP_GET, "/setup/api/log", SetupRoute::GetLog},
        {HTTP_GET, "/setup/api/log/download", SetupRoute::DownloadLog},
        {HTTP_POST, "/setup/api/bundle", SetupRoute::StartBundle},
        {HTTP_GET, "/setup/api/bundle", SetupRoute::GetBundle},
        {HTTP_POST, "/setup/api/bundle/send", SetupRoute::SendBundle},
        {HTTP_GET, "/setup/api/bundle/download", SetupRoute::DownloadBundle},
        {HTTP_GET, "/setup/api/plugins", SetupRoute::GetPlugins},
        {HTTP_POST, "/setup/api/plugins/enable", SetupRoute::EnablePlugin},
        {HTTP_POST, "/setup/api/plugins/disable", SetupRoute::DisablePlugin},
        {HTTP_POST, "/setup/api/plugins/setting", SetupRoute::SetPluginSetting},
        {HTTP_GET, "/setup/api/plugins/log", SetupRoute::GetPluginLog},
        {HTTP_GET, "/setup/api/sounds", SetupRoute::GetSounds},
        {HTTP_GET, "/setup/api/sounds/file", SetupRoute::DownloadSound},
        {HTTP_POST, "/setup/api/sounds/delete", SetupRoute::DeleteSound},
        {HTTP_GET, "/setup/api/icons", SetupRoute::GetIcons},
        {HTTP_GET, "/setup/api/icons/file", SetupRoute::DownloadIcon},
        {HTTP_POST, "/setup/api/icons/delete", SetupRoute::DeleteIcon},
        {HTTP_POST, "/setup/api/icons/revert", SetupRoute::RevertIcons},
        {HTTP_GET, "/setup/api/history", SetupRoute::GetHistory},
    };
    for (const ApiRoute& r : kApiRoutes) {
        impl->router.Handle(
            http_method_str(r.method), r.path,
            http_ctx_handler([this, raw = impl.get(), route = r.route](const HttpContextPtr& ctx) {
                SetupReply download;
                const int status =
                    setup_api(ctx->request.get(), ctx->response.get(), route, download);
                if (status >= 200 && status < 300) {
                    if (const auto action = setup_route_usage_action(route)) {
                        usage::count(*action);
                    }
                }
                if (!download.download) {
                    return status;
                }
                return start_download(
                    raw->downloads, raw->download_gate, ctx, std::move(download),
                    [pairing = hooks_.pairing, token = ctx->request->GetHeader(kPairHeaderName)] {
                        return pairing && pairing->holds(token);
                    });
            }));
    }

    // The body goes straight to the app's SetupUpload as it arrives; libhv keeps none of
    // it (a state handler takes every HP_BODY piece instead of req->body). Every upload
    // route shares the one upload slot.
    struct UploadRoute {
        const char* path;
        SetupRoute route;
    };
    static constexpr UploadRoute kUploadRoutes[] = {
        {kSoundUploadPath, SetupRoute::UploadSound},
        {kIconUploadPath, SetupRoute::UploadIcon},
    };
    for (const UploadRoute& upload_route : kUploadRoutes) {
        impl->router.Handle(
            "POST", upload_route.path,
            http_state_handler([this, raw = impl.get(), route = upload_route.route](
                                   const HttpContextPtr& ctx, http_parser_state state,
                                   const char* data, size_t size) {
                auto& uploads = raw->uploads;
                const auto it = uploads.find(ctx.get());
                switch (state) {
                case HP_HEADERS_COMPLETE: {
                    SetupReply reply = begin_upload(ctx->request.get(), route, !uploads.empty());
                    if (!reply.upload) {
                        answer_and_close(ctx, reply.status == 200 ? 500 : reply.status, reply.body);
                        return 0;
                    }
                    const auto declared = text_io::parse_int<unsigned long long>(
                        ctx->request->GetHeader("Content-Length"));
                    const uint64_t id = raw->next_upload_id++;
                    uploads[ctx.get()] = {std::move(reply.upload),
                                          static_cast<size_t>(declared.value_or(0)),
                                          0,
                                          false,
                                          ctx->request->GetHeader(kPairHeaderName),
                                          id};
                    if (hv::EventLoop* loop = currentThreadEventLoop) {
                        const hv::HttpContext* key = ctx.get();
                        std::weak_ptr<hv::HttpResponseWriter> writer = ctx->writer;
                        loop->setTimeout(
                            cfg_.upload_deadline_ms, [raw, key, id, writer](hv::TimerID) {
                                auto found = raw->uploads.find(key);
                                if (found == raw->uploads.end() || found->second.id != id) {
                                    return;
                                }
                                spdlog::info("[RemoteScreen] Web Setup upload timed out");
                                raw->uploads.erase(found); // removes the partial file
                                if (auto w = writer.lock()) {
                                    w->close(true);
                                }
                            });
                    }
                    return 0;
                }
                case HP_BODY:
                    if (it == uploads.end() || it->second.failed) {
                        return 0;
                    }
                    it->second.received += size;
                    if (it->second.received > it->second.declared ||
                        !hooks_.pairing->holds(it->second.token) ||
                        !it->second.sink->write(data, size)) {
                        it->second.failed = true;
                        uploads.erase(it); // removes what was written
                        answer_and_close(ctx, HTTP_STATUS_INTERNAL_SERVER_ERROR, {});
                    }
                    return 0;
                case HP_MESSAGE_COMPLETE: {
                    if (it == uploads.end()) {
                        return static_cast<int>(HTTP_STATUS_UNFINISHED);
                    }
                    std::shared_ptr<SetupUpload> sink = std::move(it->second.sink);
                    const bool whole = it->second.received == it->second.declared;
                    uploads.erase(it);
                    SetupReply reply = whole ? sink->finish() : SetupReply{400, {}};
                    sink.reset();
                    auto* resp = ctx->response.get();
                    resp->headers["Cache-Control"] = "no-store";
                    if (!reply.body.empty()) {
                        resp->content_type = APPLICATION_JSON;
                        resp->body = reply.body;
                    }
                    return reply.status;
                }
                case HP_ERROR:
                    // The client went away mid-body: the sink's destructor removes the
                    // partial file.
                    if (it != uploads.end()) {
                        spdlog::info("[RemoteScreen] Web Setup upload ended before its body did");
                        uploads.erase(it);
                    }
                    return 0;
                default:
                    return 0;
                }
            }));
    }

    impl->server.registerHttpService(&impl->router);
    impl->server.setListenFD(fd);
    impl->server.port = -1; // libhv opens no listener of its own; it serves fd
    impl->server.setThreadNum(1);
    impl->server.setMaxWorkerConnectionNum(kMaxConnections);
    impl->router.keepalive_timeout = cfg.idle_timeout_ms;
    if (impl->server.start() != 0) {
        spdlog::warn("[RemoteScreen] Screen server failed to start on port {}", port);
        ::close(fd);
        return false;
    }

    impl->stream_thread =
        helix::make_thread([this, raw = impl.get(), cap] { run_streams(raw, cap); });
    impl_ = std::move(impl);
    port_ = port;
    spdlog::info("[RemoteScreen] Screen server listening on {}:{}", cfg.bind_host, port);
    return true;
}

// Never from the server's loop thread (a route handler or a posted functor):
// server.stop() joins that thread, so the call would wait on itself.
void ScreenHttpServer::stop() {
    if (!impl_) {
        return;
    }
    // A handler blocked in its first-frame wait would hold stop() for the whole wait.
    store_->abort_waits();
    {
        std::lock_guard<std::mutex> lock(impl_->streams_mutex);
        impl_->stopping = true;
    }
    impl_->streams_cv.notify_all();
    if (impl_->stream_thread.joinable()) {
        impl_->stream_thread.join();
    }
    // Closed on the loop that owns them. A close the loop never runs is no leak: the
    // loop's teardown in server.stop() closes every connection, which marks each
    // writer disconnected before impl_ (and the writers it holds) is destroyed.
    // stream_loop is set only by a request the loop is running, so the post never
    // reaches a loop that has not started.
    hv::EventLoop* loop = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->streams_mutex);
        loop = impl_->stream_loop;
    }
    // No download task posts to a loop after this; the open ones close on theirs.
    hv::EventLoop* download_loop = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->download_gate->mutex);
        impl_->download_gate->stopping = true;
        download_loop = impl_->download_gate->loop;
    }
    if (download_loop) {
        download_loop->queueInLoop([raw = impl_.get()] {
            for (auto& d : raw->downloads) {
                d->cancelled.store(true);
                d->finished = true;
                d->writer->close();
            }
            raw->downloads.clear();
        });
    }
    if (loop) {
        loop->queueInLoop([raw = impl_.get()] {
            for (auto& s : raw->streams) {
                s.writer->close();
            }
            raw->streams.clear();
        });
    }
    impl_->server.stop();
    impl_.reset();
    port_ = 0;
    spdlog::info("[RemoteScreen] Screen server stopped");
}

void ScreenHttpServer::prune_closed_streams(Impl* impl) {
    auto& streams = impl->streams;
    const auto gone = std::remove_if(streams.begin(), streams.end(), [](const Impl::Stream& s) {
        return !s.writer->isConnected();
    });
    if (gone != streams.end()) {
        streams.erase(gone, streams.end());
        publish_stream_count(impl);
    }
}

void ScreenHttpServer::publish_stream_count(Impl* impl) {
    {
        std::lock_guard<std::mutex> lock(impl->streams_mutex);
        impl->stream_count = impl->streams.size();
    }
    impl->streams_cv.notify_all();
}

void ScreenHttpServer::deliver_frame(Impl* impl, const EncodedSnapshot& snap) {
    prune_closed_streams(impl);
    for (auto& s : impl->streams) {
        if (s.sent_any && s.sent_generation == snap.generation) {
            continue;
        }
        // A client that stopped reading (a phone that locked with Mainsail open)
        // would otherwise have frames queued for it until libhv's 16 MB cap.
        // Skip it until its last frame has gone out; it gets the newest one then.
        if (s.writer->writeBufsize() > 0) {
            continue;
        }
        const std::string head =
            std::string("--") + kStreamBoundary +
            "\r\nContent-Type: image/jpeg\r\nContent-Length: " + std::to_string(snap.jpeg->size()) +
            "\r\n\r\n";
        s.writer->WriteBody(head);
        s.writer->WriteBody(reinterpret_cast<const char*>(snap.jpeg->data()),
                            static_cast<int>(snap.jpeg->size()));
        s.writer->WriteBody("\r\n", 2);
        s.sent_generation = snap.generation;
        s.sent_any = true;
    }
}

void ScreenHttpServer::run_streams(Impl* impl, SnapshotRateCap cap) {
    std::unique_lock<std::mutex> lock(impl->streams_mutex);
    while (!impl->stopping) {
        if (impl->stream_count == 0) {
            impl->streams_cv.wait(lock,
                                  [impl] { return impl->stopping || impl->stream_count > 0; });
            continue;
        }
        lock.unlock();

        // An open stream is a viewer, whether or not anyone polls snapshot.jpg.
        if (store_->note_request() == ScreenFrameStore::Need::FullRedraw &&
            hooks_.request_full_redraw) {
            hooks_.request_full_redraw();
        }
        const bool printing = hooks_.is_printing && hooks_.is_printing();
        auto snap = store_->snapshot(printing, cap);

        // The frame is encoded here; only the writes go to the loop. The posted
        // functor uses impl, which outlives the loop: stop() joins the loop's
        // thread in server.stop() before destroying impl, and a functor still
        // queued then is dropped unrun.
        hv::EventLoop* loop = nullptr;
        {
            std::lock_guard<std::mutex> guard(impl->streams_mutex);
            loop = impl->stream_loop;
        }
        if (snap && loop && !impl->delivery_pending.exchange(true)) {
            loop->queueInLoop([impl, snap = std::move(snap)] {
                deliver_frame(impl, *snap);
                impl->delivery_pending.store(false);
            });
        }

        lock.lock();
        impl->streams_cv.wait_for(lock, min_encode_interval(cap, printing),
                                  [impl] { return impl->stopping; });
    }
}

int ScreenHttpServer::setup_api(HttpRequest* req, HttpResponse* resp, SetupRoute route,
                                SetupReply& download) {
    resp->headers["Cache-Control"] = "no-store";
    // A settings read can return what the browser must not see unpaired, so every
    // API route needs a paired browser, reads included, and in both modes: behind
    // nginx a DNS-rebound host name passes the Origin check, a pairing token does not.
    // The token itself, never request_pairing(): turning pairing off for control leaves
    // Web Setup needing the code.
    if (!hooks_.pairing || !hooks_.pairing->is_paired(req->GetHeader(kPairHeaderName))) {
        return static_cast<int>(HTTP_STATUS_UNAUTHORIZED);
    }
    if (setup_route_changes_state(route)) {
        // touch's cross-site rules; Web Setup is not remote control, so control is
        // not asked for (true), and pairing was checked above.
        const TouchGate gate = check_touch_request(
            true, true, req->GetHeader("Content-Type"), req->GetHeader("X-Helix-Touch"),
            req->GetHeader("Origin"), req->GetHeader("Host"), forwarded_host(cfg_.lan_mode, req),
            TouchPairing::Paired);
        if (gate != TouchGate::Allowed) {
            spdlog::debug("[RemoteScreen] setup request refused ({})", static_cast<int>(gate));
            return static_cast<int>(HTTP_STATUS_FORBIDDEN);
        }
    }
    if (!hooks_.web_setup) {
        resp->headers["Retry-After"] = "1";
        return static_cast<int>(HTTP_STATUS_SERVICE_UNAVAILABLE);
    }
    const size_t q = req->url.find('?');
    const std::string query = q == std::string::npos ? std::string() : req->url.substr(q + 1);
    SetupReply reply = hooks_.web_setup(route, req->body, req->GetHeader(kPairHeaderName), query);
    if (reply.download && reply.status == static_cast<int>(HTTP_STATUS_OK)) {
        download = std::move(reply);
        return static_cast<int>(HTTP_STATUS_OK);
    }
    if (!reply.body.empty()) {
        resp->content_type = APPLICATION_JSON;
        resp->body = reply.body;
    }
    if (reply.status == static_cast<int>(HTTP_STATUS_SERVICE_UNAVAILABLE)) {
        resp->headers["Retry-After"] = "1";
    }
    return reply.status;
}

SetupReply ScreenHttpServer::begin_upload(HttpRequest* req, SetupRoute route, bool busy) {
    if (!hooks_.pairing || !hooks_.pairing->is_paired(req->GetHeader(kPairHeaderName))) {
        return {static_cast<int>(HTTP_STATUS_UNAUTHORIZED)};
    }
    const TouchGate gate = check_touch_request(
        true, true, req->GetHeader("Content-Type"), req->GetHeader("X-Helix-Touch"),
        req->GetHeader("Origin"), req->GetHeader("Host"), forwarded_host(cfg_.lan_mode, req),
        TouchPairing::Paired);
    if (gate != TouchGate::Allowed) {
        spdlog::debug("[RemoteScreen] upload refused ({})", static_cast<int>(gate));
        return {static_cast<int>(HTTP_STATUS_FORBIDDEN)};
    }
    if (busy || !hooks_.web_setup) {
        return {static_cast<int>(HTTP_STATUS_SERVICE_UNAVAILABLE)};
    }
    const size_t q = req->url.find('?');
    const std::string query = q == std::string::npos ? std::string() : req->url.substr(q + 1);
    return hooks_.web_setup(route, req->GetHeader("Content-Length"),
                            req->GetHeader(kPairHeaderName), query);
}

TouchPairing ScreenHttpServer::request_pairing(HttpRequest* req) const {
    // The token is asked for in both modes (#2233); with pairing off, the Host check
    // stands in for it in both modes too, since nginx passes the browser's Host on.
    const bool token_paired =
        hooks_.pairing && hooks_.pairing->is_paired(req->GetHeader(kPairHeaderName));
    return touch_pairing(pairing_required_.load(), token_paired, req->GetHeader("Host"),
                         cfg_.device_hostname);
}

int ScreenHttpServer::port() const {
    return port_;
}

void ScreenHttpServer::set_control_allowed(bool allowed) {
    control_allowed_.store(allowed);
}

void ScreenHttpServer::set_pairing_required(bool required) {
    pairing_required_.store(required);
}

} // namespace helix
