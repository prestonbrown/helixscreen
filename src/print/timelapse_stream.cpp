// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_stream.h"

#include "timelapse_stream_server.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace helix::timelapse {

namespace {

char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equals_ignore_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

std::string_view trim_blanks(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

/// Digits only, no overflow; false otherwise.
bool parse_decimal(std::string_view s, uint64_t& out) {
    if (s.empty()) {
        return false;
    }
    uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - digit) / 10) {
            return false;
        }
        v = v * 10 + digit;
    }
    out = v;
    return true;
}

/// Compares in time independent of where the bytes first differ.
bool same_secret(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

} // namespace

// StreamedVideo

StreamedVideo::StreamedVideo(std::unique_ptr<IFileRangeReader> reader, std::string name)
    : reader_(std::move(reader)), name_(std::move(name)) {
    if (!reader_) {
        set_fault(StreamFault::Failed);
    }
}

StreamedVideo::~StreamedVideo() {
    cancel();
    {
        std::lock_guard<std::mutex> lock(server_mutex_);
        server_.reset();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    spdlog::debug("[TimelapseStream] Closed {}: {} cached block(s) freed", name_, blocks_.size());
}

void StreamedVideo::set_fault(StreamFault fault) {
    int none = static_cast<int>(StreamFault::None);
    fault_.compare_exchange_strong(none, static_cast<int>(fault));
}

void StreamedVideo::cancel() {
    set_fault(StreamFault::Cancelled);
    if (reader_) {
        reader_->cancel();
    }
}

const StreamedVideo::Block* StreamedVideo::block_locked(uint64_t index) {
    for (Block& block : blocks_) {
        if (block.index == index) {
            block.last_use = ++use_clock_;
            return &block;
        }
    }
    if (fault() != StreamFault::None) {
        return nullptr;
    }
    const uint64_t start = index * kBlockBytes;
    size_t want = kBlockBytes;
    if (size_) {
        if (start >= *size_) {
            return nullptr;
        }
        want = static_cast<size_t>(std::min<uint64_t>(want, *size_ - start));
    }

    std::vector<uint8_t> bytes(want);
    const IFileRangeReader::Result r = reader_->read_at(start, bytes.data(), want);
    switch (r.status) {
    case RangeReadStatus::Ok:
        break;
    case RangeReadStatus::RangeUnsupported:
        set_fault(StreamFault::RangeUnsupported);
        return nullptr;
    case RangeReadStatus::Cancelled:
        set_fault(StreamFault::Cancelled);
        return nullptr;
    case RangeReadStatus::End:
    case RangeReadStatus::Failed:
        spdlog::warn("[TimelapseStream] {}: block at {} could not be read", name_, start);
        set_fault(StreamFault::Failed);
        return nullptr;
    }
    if (!size_) {
        const uint64_t total = reader_->size();
        if (total == 0) {
            set_fault(StreamFault::Failed);
            return nullptr;
        }
        size_ = total;
    }
    // A block ends early only where the file does.
    const uint64_t expected = std::min<uint64_t>(kBlockBytes, *size_ - start);
    if (r.got != expected) {
        spdlog::warn("[TimelapseStream] {}: short read at {} ({} of {} bytes)", name_, start, r.got,
                     expected);
        set_fault(StreamFault::Failed);
        return nullptr;
    }
    bytes.resize(r.got);

    if (blocks_.size() >= kCachedBlocks) {
        auto oldest =
            std::min_element(blocks_.begin(), blocks_.end(), [](const Block& a, const Block& b) {
                return a.last_use < b.last_use;
            });
        blocks_.erase(oldest);
    }
    blocks_.push_back(Block{index, std::move(bytes), ++use_clock_});
    return &blocks_.back();
}

std::optional<uint64_t> StreamedVideo::size() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!size_ && !block_locked(0)) {
        return std::nullopt;
    }
    if (fault() != StreamFault::None) {
        return std::nullopt;
    }
    return size_;
}

int64_t StreamedVideo::read_at(uint64_t offset, uint8_t* dst, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fault() != StreamFault::None || (!size_ && !block_locked(0))) {
        return -1;
    }
    if (offset >= *size_) {
        return 0;
    }
    len = static_cast<size_t>(std::min<uint64_t>(len, *size_ - offset));
    size_t done = 0;
    while (done < len) {
        const uint64_t pos = offset + done;
        const uint64_t index = pos / kBlockBytes;
        const Block* block = block_locked(index);
        if (!block) {
            return -1;
        }
        const size_t in_block = static_cast<size_t>(pos - index * kBlockBytes);
        const size_t take = std::min(len - done, block->bytes.size() - in_block);
        std::memcpy(dst + done, block->bytes.data() + in_block, take);
        done += take;
    }
    return static_cast<int64_t>(done);
}

std::string StreamedVideo::loopback_url() {
    std::lock_guard<std::mutex> lock(server_mutex_);
    if (!server_tried_) {
        server_tried_ = true;
        auto server = std::make_unique<StreamLoopbackServer>(*this);
        if (server->start()) {
            server_ = std::move(server);
        } else {
            spdlog::warn("[TimelapseStream] {}: the loopback server could not start", name_);
        }
    }
    return server_ ? server_->url() : std::string{};
}

// Request rules

std::string_view header_value(std::string_view head, std::string_view name) {
    size_t pos = head.find("\r\n");
    while (pos != std::string_view::npos) {
        const size_t start = pos + 2;
        const size_t end = head.find("\r\n", start);
        const std::string_view line = head.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos && equals_ignore_case(line.substr(0, colon), name)) {
            return trim_blanks(line.substr(colon + 1));
        }
        pos = end;
    }
    return {};
}

std::optional<std::pair<uint64_t, uint64_t>> parse_range_header(std::string_view value,
                                                                uint64_t size) {
    value = trim_blanks(value);
    constexpr std::string_view kUnit = "bytes=";
    if (size == 0 || value.size() < kUnit.size() ||
        !equals_ignore_case(value.substr(0, kUnit.size()), kUnit)) {
        return std::nullopt;
    }
    value = trim_blanks(value.substr(kUnit.size()));
    const size_t dash = value.find('-');
    if (dash == std::string_view::npos || value.find(',') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view first_text = trim_blanks(value.substr(0, dash));
    const std::string_view last_text = trim_blanks(value.substr(dash + 1));
    uint64_t first = 0;
    uint64_t last = 0;
    if (first_text.empty()) {
        // A suffix: the last n bytes.
        if (!parse_decimal(last_text, last) || last == 0) {
            return std::nullopt;
        }
        return std::make_pair(size > last ? size - last : 0, size - 1);
    }
    if (!parse_decimal(first_text, first) || first >= size) {
        return std::nullopt;
    }
    if (last_text.empty()) {
        return std::make_pair(first, size - 1);
    }
    if (!parse_decimal(last_text, last) || last < first) {
        return std::nullopt;
    }
    return std::make_pair(first, std::min(last, size - 1));
}

LoopbackVerdict judge_loopback_request(std::string_view head, std::string_view token,
                                       std::string_view address, int port) {
    const std::string_view line = head.substr(0, head.find("\r\n"));
    const size_t sp1 = line.find(' ');
    const size_t sp2 = sp1 == std::string_view::npos ? sp1 : line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || line.find(' ', sp2 + 1) != std::string_view::npos) {
        return LoopbackVerdict::BadRequest;
    }
    const std::string_view method = line.substr(0, sp1);
    const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view version = line.substr(sp2 + 1);
    if (version.substr(0, 7) != "HTTP/1.") {
        return LoopbackVerdict::BadRequest;
    }
    if (method != "GET" && method != "HEAD") {
        return LoopbackVerdict::BadMethod;
    }
    // A web page that rebinds a name of its own to this address sends that
    // name as Host: only the bare address is served.
    if (header_value(head, "Host") != std::string(address) + ":" + std::to_string(port)) {
        return LoopbackVerdict::Forbidden;
    }
    const std::string want = "/" + std::string(token) + "/video.mp4";
    if (token.empty() || !same_secret(target, want)) {
        return LoopbackVerdict::NotFound;
    }
    return LoopbackVerdict::Serve;
}

} // namespace helix::timelapse
