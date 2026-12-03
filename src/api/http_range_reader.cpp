// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "http_range_reader.h"

#include "hv/HttpClient.h"
#include "hv/HttpMessage.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace helix::http_range {

namespace {

/// Requests in a row that bring no byte before a read gives up.
constexpr int kMaxFruitlessRequests = 2;

/// Digits at the front of @p s into @p out; false on none or on overflow.
bool take_number(std::string_view& s, uint64_t& out) {
    size_t i = 0;
    uint64_t v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        const uint64_t digit = static_cast<uint64_t>(s[i] - '0');
        if (v > (UINT64_MAX - digit) / 10) {
            return false;
        }
        v = v * 10 + digit;
        ++i;
    }
    if (i == 0) {
        return false;
    }
    out = v;
    s.remove_prefix(i);
    return true;
}

bool take_char(std::string_view& s, char c) {
    if (s.empty() || s.front() != c) {
        return false;
    }
    s.remove_prefix(1);
    return true;
}

} // namespace

std::optional<ContentRange> parse_content_range(std::string_view value) {
    while (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
    }
    constexpr std::string_view kUnit = "bytes ";
    if (value.size() < kUnit.size()) {
        return std::nullopt;
    }
    for (size_t i = 0; i < kUnit.size(); ++i) {
        const char c = value[i];
        const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (lower != kUnit[i]) {
            return std::nullopt;
        }
    }
    value.remove_prefix(kUnit.size());
    ContentRange r;
    if (!take_number(value, r.first) || !take_char(value, '-') || !take_number(value, r.last) ||
        !take_char(value, '/') || !take_number(value, r.total)) {
        return std::nullopt;
    }
    while (!value.empty() && value.back() == ' ') {
        value.remove_suffix(1);
    }
    if (!value.empty() || r.first > r.last || r.last >= r.total) {
        return std::nullopt;
    }
    return r;
}

RangeAnswer classify_range_answer(int status, const std::optional<ContentRange>& range,
                                  uint64_t offset, uint64_t known_total) {
    switch (status) {
    case 200:
        return RangeAnswer::WholeFile;
    case 416:
        return RangeAnswer::PastEnd;
    case 206:
        break;
    default:
        return RangeAnswer::Unusable;
    }
    if (!range || range->first != offset || range->total > kMaxFileBytes ||
        (known_total != 0 && range->total != known_total)) {
        return RangeAnswer::Unusable;
    }
    return RangeAnswer::Partial;
}

struct HttpRangeReader::Attempt {
    bool answered = false; ///< a response head arrived
    RangeAnswer answer = RangeAnswer::Unusable;
    size_t promised = 0; ///< bytes of the request the 206 covers
    size_t got = 0;
    int rc = 0;
    int status = 0;
};

struct HttpRangeReader::Connection {
    hv::HttpClient client; ///< keep-alive across reads
    std::mutex inflight_mutex;
    std::shared_ptr<HttpRequest> inflight; ///< the request cancel() stops
};

HttpRangeReader::HttpRangeReader(std::string url, ReaderTimeouts timeouts)
    : url_(std::move(url)), timeouts_(timeouts), conn_(std::make_unique<Connection>()) {
    conn_->client.setRecvIdleTimeout(timeouts_.idle_ms);
    conn_->client.setRecvSlice(timeouts_.slice_ms);
}

HttpRangeReader::~HttpRangeReader() = default;

void HttpRangeReader::cancel() {
    cancelled_.store(true);
    std::lock_guard<std::mutex> lock(conn_->inflight_mutex);
    if (conn_->inflight) {
        conn_->inflight->Cancel();
    }
}

HttpRangeReader::Attempt HttpRangeReader::request_once(uint64_t offset, uint8_t* dst, size_t len) {
    auto req = std::make_shared<HttpRequest>();
    req->method = HTTP_GET;
    req->url = url_;
    // The idle timeout bounds a quiet server; this bounds only a pathological trickle.
    req->timeout = 600;
    req->connect_timeout = static_cast<uint16_t>(timeouts_.connect_s);
    // A redirect could carry the request, and the API key the request hook
    // adds for this host, somewhere else; a 3xx is a failed read instead.
    req->redirect = false;
    req->retry_count = 0;
    req->SetHeader("Range",
                   "bytes=" + std::to_string(offset) + "-" + std::to_string(offset + len - 1));

    Attempt a;
    HttpRequest* raw = req.get();
    req->http_cb = [&a, raw, this, offset, dst, len](HttpMessage* msg, http_parser_state state,
                                                     const char* data, size_t n) {
        if (state == HP_HEADERS_COMPLETE) {
            // A keep-alive resend starts over: its body lands from dst again.
            a.answered = true;
            a.got = 0;
            // The client parses responses, so the message is one.
            a.status = static_cast<HttpResponse*>(msg)->status_code;
            const auto range = parse_content_range(msg->GetHeader("Content-Range"));
            a.answer = classify_range_answer(a.status, range, offset, size_.load());
            if (a.answer != RangeAnswer::Partial) {
                raw->Cancel();
                return;
            }
            size_.store(range->total);
            a.promised = static_cast<size_t>(std::min<uint64_t>(len, range->last - offset + 1));
            return;
        }
        if (state != HP_BODY || data == nullptr || n == 0 || a.answer != RangeAnswer::Partial) {
            return;
        }
        if (cancelled_.load()) {
            raw->Cancel();
            return;
        }
        const size_t take = std::min(n, a.promised - a.got);
        std::memcpy(dst + a.got, data, take);
        a.got += take;
        if (a.got == a.promised) {
            // More than promised is not ours to read; the connection closes.
            if (take < n) {
                raw->Cancel();
            }
        }
    };

    {
        std::lock_guard<std::mutex> lock(conn_->inflight_mutex);
        conn_->inflight = req;
        if (cancelled_.load()) {
            req->Cancel();
        }
    }
    HttpResponse resp;
    a.rc = conn_->client.send(req.get(), &resp);
    {
        std::lock_guard<std::mutex> lock(conn_->inflight_mutex);
        conn_->inflight.reset();
    }
    return a;
}

IFileRangeReader::Result HttpRangeReader::read_at(uint64_t offset, uint8_t* dst, size_t len) {
    std::lock_guard<std::mutex> lock(read_mutex_);
    size_t got = 0;
    int fruitless = 0;
    while (true) {
        if (cancelled_.load()) {
            return {RangeReadStatus::Cancelled, got};
        }
        const uint64_t known = size_.load();
        if (known != 0 && offset + got >= known) {
            return got > 0 ? Result{RangeReadStatus::Ok, got} : Result{RangeReadStatus::End, 0};
        }
        size_t want = len - got;
        if (known != 0) {
            want = static_cast<size_t>(std::min<uint64_t>(want, known - (offset + got)));
        }
        if (want == 0) {
            return {RangeReadStatus::Ok, got};
        }

        const Attempt a = request_once(offset + got, dst + got, want);
        if (cancelled_.load()) {
            return {RangeReadStatus::Cancelled, got};
        }
        if (a.answered && a.answer == RangeAnswer::WholeFile) {
            spdlog::warn("[RangeReader] {} ignores Range: it cannot be read by parts", url_);
            return {RangeReadStatus::RangeUnsupported, got};
        }
        if (a.answered && a.answer == RangeAnswer::PastEnd) {
            return got > 0 ? Result{RangeReadStatus::Ok, got} : Result{RangeReadStatus::End, 0};
        }
        if (a.answered && a.answer == RangeAnswer::Unusable) {
            spdlog::warn("[RangeReader] {} answered bytes {}+ with HTTP {} and an unusable range",
                         url_, offset + got, a.status);
            return {RangeReadStatus::Failed, got};
        }
        got += a.got;
        if (got == len) {
            return {RangeReadStatus::Ok, got};
        }
        // A short answer: the server sent less than asked, or the connection
        // dropped. The rest is asked for again from where it stopped.
        fruitless = a.got > 0 ? 0 : fruitless + 1;
        if (fruitless >= kMaxFruitlessRequests) {
            spdlog::warn("[RangeReader] {} stopped sending at byte {} (rc {})", url_, offset + got,
                         a.rc);
            return {RangeReadStatus::Failed, got};
        }
    }
}

} // namespace helix::http_range
