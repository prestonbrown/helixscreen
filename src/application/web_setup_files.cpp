// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_files.h"

#include "core/data_root_resolver.h"
#include "core/http_executor.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "json_utils.h"
#include "logging_init.h"
#include "system/debug_bundle_collector.h"
#include "system/log_collector.h"
#include "system/text_sanitizer.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <system_error>
#include <unistd.h>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

SetupReply json_reply(int status, const nlohmann::json& j) {
    return {status, json_util::safe_dump(j)};
}

/// Opens @p path for reading and reports its size, or false.
bool open_sized(const std::string& path, std::ifstream& in, uint64_t& size) {
    std::error_code ec;
    const auto len = std::filesystem::file_size(path, ec);
    if (ec) {
        return false;
    }
    in.open(path, std::ios::binary);
    if (!in) {
        return false;
    }
    size = static_cast<uint64_t>(len);
    return true;
}

/// Reads up to kDownloadPieceBytes of @p remaining from @p in into @p out.
bool read_piece(std::ifstream& in, uint64_t& remaining, std::string& out) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, kDownloadPieceBytes));
    out.resize(want);
    in.read(out.data(), static_cast<std::streamsize>(want));
    const auto got = static_cast<size_t>(in.gcount());
    out.resize(got);
    remaining -= got;
    // A file that shrank under the read ends early; what was read is still good.
    if (got < want) {
        remaining = 0;
    }
    return got > 0 || want == 0;
}

} // namespace

std::string query_param(const std::string& query, std::string_view name) {
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) {
            amp = query.size();
        }
        const std::string_view pair(query.data() + pos, amp - pos);
        if (pair.size() > name.size() && pair.substr(0, name.size()) == name &&
            pair[name.size()] == '=') {
            return std::string(pair.substr(name.size() + 1));
        }
        pos = amp + 1;
    }
    return {};
}

int log_lines_from_query(const std::string& query) {
    const auto n = text_io::parse_leading<int>(query_param(query, "lines"));
    return n ? std::clamp(*n, 1, kMaxLogLines) : kDefaultLogLines;
}

std::shared_ptr<RedactedFileDownload> RedactedFileDownload::open(const std::string& path,
                                                                 Redact redact) {
    std::shared_ptr<RedactedFileDownload> d(new RedactedFileDownload());
    if (!open_sized(path, d->in_, d->remaining_)) {
        return nullptr;
    }
    d->redact_ = std::move(redact);
    return d;
}

SetupDownload::Piece RedactedFileDownload::next(std::string& out) {
    out.clear();
    std::string raw;
    if (remaining_ > 0 && !read_piece(in_, remaining_, raw)) {
        return Piece::Failed;
    }
    size_t start = 0;
    while (start <= raw.size()) {
        const size_t nl = raw.find('\n', start);
        const size_t end = nl == std::string::npos ? raw.size() : nl;
        if (!skipping_) {
            carry_.append(raw, start, end - start);
            // An over-long line is dropped whole, never cut: a cut can fall between a
            // key and its value, and redacting the parts apart would pass the value.
            if (carry_.size() > kMaxLogLineBytes) {
                out += kLongLineMarker;
                carry_.clear();
                skipping_ = true;
            }
        }
        if (nl == std::string::npos) {
            break;
        }
        if (skipping_) {
            out += '\n';
            skipping_ = false;
        } else {
            out += redact_(carry_);
            out += '\n';
            carry_.clear();
        }
        start = nl + 1;
    }
    if (remaining_ == 0) {
        if (!carry_.empty()) {
            out += redact_(carry_);
            carry_.clear();
        }
        return Piece::Done;
    }
    return Piece::More;
}

std::shared_ptr<FileDownload> FileDownload::open(const std::string& path) {
    std::shared_ptr<FileDownload> d(new FileDownload());
    // O_NONBLOCK keeps a FIFO from blocking the open; the fstat then refuses it.
    d->fd_ = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st {};
    if (d->fd_ < 0 || ::fstat(d->fd_, &st) != 0 || !S_ISREG(st.st_mode)) {
        return nullptr; // the destructor closes the descriptor
    }
    d->remaining_ = static_cast<uint64_t>(st.st_size);
    return d;
}

FileDownload::~FileDownload() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

SetupDownload::Piece FileDownload::next(std::string& out) {
    out.clear();
    if (remaining_ == 0) {
        return Piece::Done;
    }
    const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining_, kDownloadPieceBytes));
    out.resize(want);
    ssize_t n = 0;
    do {
        n = ::read(fd_, out.data(), want);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        out.clear();
        return Piece::Failed;
    }
    // A file that shrank under the read fails the transfer: a short download must never
    // look whole.
    if (static_cast<size_t>(n) < want) {
        out.clear();
        return Piece::Failed;
    }
    remaining_ -= static_cast<uint64_t>(n);
    return remaining_ == 0 ? Piece::Done : Piece::More;
}

SetupDownload::Piece MadeDownload::next(std::string& out) {
    out = make_ ? make_() : std::string();
    return Piece::Done;
}

uint64_t disk_free_bytes(const std::string& dir) {
    struct statvfs st {};
    if (::statvfs(dir.c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<uint64_t>(st.f_bavail) * st.f_frsize;
}

bool write_file_atomically(const std::string& path, const std::vector<uint8_t>& bytes,
                           const std::function<uint64_t(const std::string& dir)>& free_bytes,
                           std::string& error) {
    namespace fs = std::filesystem;
    const fs::path target(path);
    const fs::path dir = target.parent_path();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        error = "cannot create " + dir.string();
        return false;
    }
    if (free_bytes && free_bytes(dir.string()) < bytes.size() + kSpareDiskBytes) {
        error = "not enough free space";
        return false;
    }
    const fs::path tmp = dir / (target.filename().string() + ".part");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            error = "write failed";
            return false;
        }
    }
    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        error = "rename failed";
        return false;
    }
    return true;
}

FilesEndpoint::FilesEndpoint(Env env) : env_(std::move(env)) {
    // A bundle left by an earlier run belongs to no one now.
    forget();
}

std::string FilesEndpoint::bundle_path() const {
    return env_.bundle_dir + "/" + kBundleFileName;
}

void FilesEndpoint::forget() {
    drop_bundle();
    send_ = std::make_shared<Send>();
}

void FilesEndpoint::drop_bundle() {
    bundle_->generation++;
    bundle_->state = BundleState::Idle;
    bundle_->size = 0;
    bundle_->created = 0;
    bundle_->error.clear();
    std::error_code ec;
    std::filesystem::remove(bundle_path(), ec);
    std::filesystem::remove(bundle_path() + ".part", ec);
}

SetupReply FilesEndpoint::bundle_status() const {
    const char* state = "idle";
    switch (bundle_->state) {
    case BundleState::Idle:
        break;
    case BundleState::Working:
        state = "working";
        break;
    case BundleState::Ready:
        state = "ready";
        break;
    case BundleState::Failed:
        state = "failed";
        break;
    }
    nlohmann::json j = {{"state", state}};
    if (bundle_->state == BundleState::Ready) {
        j["size"] = bundle_->size;
        j["created"] = bundle_->created;
    }
    if (bundle_->state == BundleState::Failed) {
        j["error"] = bundle_->error;
    }
    switch (send_->state) {
    case SendState::Idle:
        break;
    case SendState::Sending:
        j["send"] = {{"state", "sending"}};
        break;
    case SendState::Sent:
        j["send"] = {{"state", "sent"}, {"share_code", send_->share_code}, {"text", send_->text}};
        break;
    case SendState::Failed:
        j["send"] = {{"state", "failed"}, {"text", send_->text}};
        break;
    }
    return json_reply(200, j);
}

SetupReply FilesEndpoint::send_bundle() {
    if (!env_.send_bundle) {
        return {503, {}};
    }
    if (send_->state == SendState::Sending) {
        BundleResult busy;
        busy.busy = true;
        return json_reply(409, {{"reason", "sending"}, {"text", bundle_outcome_text(busy)}});
    }
    auto send = std::make_shared<Send>();
    send->state = SendState::Sending;
    auto refused = std::make_shared<BundleResult>();
    env_.send_bundle([weak = std::weak_ptr<Send>(send), refused](const BundleResult& result) {
        *refused = result;
        if (auto done = weak.lock()) {
            done->state = result.success ? SendState::Sent : SendState::Failed;
            done->share_code = result.share_code;
            done->text = bundle_outcome_text(result);
        }
    });
    // Already answered: it was refused, and the last send's outcome stays on the page.
    if (send->state == SendState::Failed) {
        nlohmann::json j = {{"text", send->text}};
        if (refused->retry_after_s > 0) {
            j["retry_after"] = refused->retry_after_s;
        }
        return json_reply(refused->uploads_disabled ? 403 : refused->busy ? 409 : 429, j);
    }
    send_ = std::move(send);
    return json_reply(202, {{"state", "sending"}});
}

SetupReply FilesEndpoint::start_bundle() {
    if (bundle_->state == BundleState::Working) {
        return json_reply(409, {{"state", "working"}});
    }
    if (!env_.prepare_bundle || !env_.run_slow || !env_.to_ui) {
        return {503, {}};
    }
    const int64_t now = env_.now_steady ? env_.now_steady() : 0;
    if (bundle_->state == BundleState::Ready &&
        now - bundle_->created_steady < kBundleReuseSeconds) {
        return bundle_status(); // fresh enough: the page downloads this one
    }
    if (started_any_ && now - last_start_ < kBundleCooldownSeconds) {
        return json_reply(429, {{"reason", "cooldown"},
                                {"retry_after", kBundleCooldownSeconds - (now - last_start_)}});
    }
    started_any_ = true;
    last_start_ = now;
    drop_bundle();
    bundle_->state = BundleState::Working;
    const uint64_t generation = bundle_->generation;
    auto build = env_.prepare_bundle();
    const std::string path = bundle_path();
    std::weak_ptr<Bundle> weak = bundle_;
    auto to_ui = env_.to_ui;
    auto free_bytes = env_.free_bytes;
    auto now_unix = env_.now_unix;
    auto now_steady = env_.now_steady;
    spdlog::info("[WebSetup] Making a debug bundle for a paired browser");
    env_.run_slow([build = std::move(build), path, weak, generation, to_ui, free_bytes, now_unix,
                   now_steady] {
        std::string error;
        uint64_t size = 0;
        const std::vector<uint8_t> bytes = build ? build() : std::vector<uint8_t>{};
        if (bytes.empty()) {
            error = "the bundle could not be made";
        } else if (write_file_atomically(path, bytes, free_bytes, error)) {
            size = bytes.size();
        }
        const int64_t created = now_unix ? now_unix() : 0;
        const int64_t created_steady = now_steady ? now_steady() : 0;
        to_ui([weak, generation, path, error, size, created, created_steady] {
            auto bundle = weak.lock();
            if (!bundle || bundle->generation != generation) {
                // Forgotten while it was being made: nobody may download it now.
                std::error_code ec;
                std::filesystem::remove(path, ec);
                return;
            }
            if (!error.empty()) {
                spdlog::warn("[WebSetup] Debug bundle failed: {}", error);
                bundle->state = BundleState::Failed;
                bundle->error = error;
                return;
            }
            bundle->state = BundleState::Ready;
            bundle->size = size;
            bundle->created = created;
            bundle->created_steady = created_steady;
        });
    });
    return json_reply(202, {{"state", "working"}});
}

SetupReply FilesEndpoint::handle(SetupRoute route, const std::string& /*body*/,
                                 const std::string& query) {
    switch (route) {
    case SetupRoute::GetLog: {
        const int lines = log_lines_from_query(query);
        auto tail = env_.log_tail;
        SetupReply r;
        r.download = std::make_shared<MadeDownload>(
            [tail, lines] { return tail ? tail(lines) : std::string(); });
        r.content_type = "text/plain; charset=utf-8";
        return r;
    }
    case SetupRoute::DownloadLog: {
        SetupReply r;
        r.content_type = "text/plain; charset=utf-8";
        r.filename = "helixscreen.log";
        const std::string file = env_.log_file ? env_.log_file() : std::string();
        if (!file.empty()) {
            r.download = RedactedFileDownload::open(file, env_.redact_line);
        }
        if (!r.download) {
            // No file of its own (the journal or syslog): the lines this process holds.
            auto tail = env_.log_tail;
            r.download =
                std::make_shared<MadeDownload>([tail] { return tail ? tail(0) : std::string(); });
        }
        return r;
    }
    case SetupRoute::StartBundle:
        return start_bundle();
    case SetupRoute::GetBundle:
        return bundle_status();
    case SetupRoute::SendBundle:
        return send_bundle();
    case SetupRoute::DownloadBundle: {
        if (bundle_->state != BundleState::Ready) {
            return json_reply(404, {{"reason", "no_bundle"}});
        }
        SetupReply r;
        r.download = FileDownload::open(bundle_path());
        if (!r.download) {
            drop_bundle();
            return json_reply(404, {{"reason", "no_bundle"}});
        }
        r.content_type = "application/gzip";
        char name[64];
        const std::time_t t = static_cast<std::time_t>(bundle_->created);
        std::tm tm{};
        gmtime_r(&t, &tm);
        std::strftime(name, sizeof(name), "helixscreen-bundle-%Y%m%d-%H%M%S.json.gz", &tm);
        r.filename = name;
        return r;
    }
    default:
        return {404, {}};
    }
}

FilesEndpoint::Env app_files_env() {
    FilesEndpoint::Env env;
    // 0 lines: everything the ring holds, as a bundle ships.
    env.log_tail = [](int lines) { return DebugBundleCollector::collect_log_tail(lines); };
    env.log_file = [] { return logging::effective_log_file_path(); };
    env.redact_line = [](const std::string& line) { return helix::sanitize_value(line); };
    env.bundle_dir = get_user_config_dir() + "/web_setup";
    // What the touchscreen's bundle carries with "include logs" on.
    BundleOptions options;
    options.include_klipper_logs = true;
    options.include_moonraker_logs = true;
    env.send_bundle = [options](std::function<void(const BundleResult&)> done) {
        DebugBundleCollector::upload_async(options, std::move(done));
    };
    env.prepare_bundle = [options]() -> std::function<std::vector<uint8_t>()> {
        auto prepared = std::make_shared<DebugBundleCollector::PreparedBundle>(
            DebugBundleCollector::prepare(options));
        return [prepared] { return DebugBundleCollector::build_compressed(*prepared); };
    };
    env.run_slow = [](std::function<void()> work) {
        http::HttpExecutor::slow().submit(std::move(work));
    };
    env.to_ui = [](std::function<void()> work) {
        ui::queue_update("web_setup::bundle", std::move(work));
    };
    env.free_bytes = disk_free_bytes;
    env.now_unix = [] { return static_cast<int64_t>(std::time(nullptr)); };
    env.now_steady = [] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
    };
    return env;
}

} // namespace helix::web_setup
