// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/compressed_record_log.h"

#include "lz4_bundled.h"

#include <algorithm>
#include <climits>
#include <cstring>

namespace helix {

namespace {

/// Sealed chunks a pool of @p pool_bytes can index. A chunk compressing past
/// 512:1 is rare enough that losing the oldest chunks to a full index is fine.
size_t chunk_slots_for(size_t pool_bytes) {
    return pool_bytes / 512 + 4;
}

size_t compress_bound(size_t raw) {
    return static_cast<size_t>(LZ4_compressBound(static_cast<int>(raw)));
}

} // namespace

CompressedRecordLog::CompressedRecordLog(size_t min_records, size_t chunk_bytes, size_t pool_bytes)
    : min_records_(min_records), open_(std::max<size_t>(chunk_bytes, 64)),
      pool_(chunk_slots_for(std::max(pool_bytes, 2 * compress_bound(open_.size()))),
            std::max(pool_bytes, 2 * compress_bound(open_.size()))),
      lz4_state_((static_cast<size_t>(LZ4_sizeofState()) + sizeof(uint64_t) - 1) /
                 sizeof(uint64_t)) {}

void CompressedRecordLog::append(std::initializer_list<std::string_view> parts) {
    size_t total = 0;
    for (std::string_view part : parts) {
        total += part.size();
    }
    const size_t length = std::min(total, max_record_bytes());
    if (open_size_ + kLengthBytes + length > open_.size()) {
        seal();
    }
    newest_offset_ = open_size_;
    const auto length32 = static_cast<uint32_t>(length);
    std::memcpy(open_.data() + open_size_, &length32, kLengthBytes);
    size_t at = open_size_ + kLengthBytes;
    size_t left = length;
    for (std::string_view part : parts) {
        const size_t n = std::min(part.size(), left);
        if (n > 0) {
            std::memcpy(open_.data() + at, part.data(), n);
        }
        at += n;
        left -= n;
    }
    open_size_ = at;
    ++open_records_;
    evict_for_record_count();
}

char* CompressedRecordLog::newest() {
    return open_records_ > 0 ? open_.data() + newest_offset_ + kLengthBytes : nullptr;
}

size_t CompressedRecordLog::newest_size() const {
    if (open_records_ == 0) {
        return 0;
    }
    uint32_t length = 0;
    std::memcpy(&length, open_.data() + newest_offset_, kLengthBytes);
    return length;
}

void CompressedRecordLog::seal() {
    if (open_records_ == 0) {
        return;
    }
    const size_t raw = open_size_;
    const size_t bound = compress_bound(raw);
    // Log text compresses about 3:1, so half the raw size nearly always fits;
    // the bound always does, and the pool holds two of those.
    size_t want = raw / 2 + 64;
    for (;;) {
        const auto room = pool_.reserve_back(want);
        const int written = LZ4_compress_fast_extState(
            lz4_state_.data(), open_.data(), room.data, static_cast<int>(raw),
            static_cast<int>(std::min<size_t>(room.size, INT_MAX)), /*acceleration=*/1);
        if (written > 0) {
            pool_.commit_back({static_cast<uint32_t>(raw), static_cast<uint32_t>(open_records_)},
                              static_cast<size_t>(written));
            break;
        }
        if (want >= bound) {
            break; // Cannot happen with a pool of two bounds; drop the chunk.
        }
        want = bound;
    }
    open_size_ = 0;
    open_records_ = 0;
    recount_sealed();
}

void CompressedRecordLog::evict_for_record_count() {
    while (!pool_.empty() && size() - pool_.meta(0).records >= min_records_) {
        sealed_records_ -= pool_.meta(0).records;
        pool_.pop_front();
    }
}

void CompressedRecordLog::recount_sealed() {
    sealed_records_ = 0;
    for (size_t i = 0; i < pool_.size(); ++i) {
        sealed_records_ += pool_.meta(i).records;
    }
}

void CompressedRecordLog::split(std::string_view chunk, std::vector<std::string_view>& out) {
    size_t at = 0;
    while (chunk.size() - at >= kLengthBytes) {
        uint32_t length = 0;
        std::memcpy(&length, chunk.data() + at, kLengthBytes);
        at += kLengthBytes;
        if (length > chunk.size() - at) {
            return;
        }
        out.emplace_back(chunk.data() + at, length);
        at += length;
    }
}

std::vector<std::string_view> CompressedRecordLog::tail(size_t max_records,
                                                        std::vector<std::string>& storage) const {
    std::vector<std::string_view> open_records;
    split(std::string_view(open_.data(), open_size_), open_records);

    const size_t want = max_records == 0 ? size() : std::min(max_records, size());
    size_t have = open_records.size();
    size_t first_chunk = pool_.size();
    while (have < want && first_chunk > 0) {
        --first_chunk;
        have += pool_.meta(first_chunk).records;
    }

    // Reserved up front: the views below point into these strings.
    storage.clear();
    storage.reserve(pool_.size() - first_chunk);
    std::vector<std::string_view> out;
    out.reserve(have);
    for (size_t i = first_chunk; i < pool_.size(); ++i) {
        const ChunkInfo& info = pool_.meta(i);
        const std::string_view packed = pool_.text(i);
        std::string& raw = storage.emplace_back(info.raw_size, '\0');
        const int got =
            LZ4_decompress_safe(packed.data(), raw.data(), static_cast<int>(packed.size()),
                                static_cast<int>(info.raw_size));
        if (got != static_cast<int>(info.raw_size)) {
            raw.clear();
            continue;
        }
        split(raw, out);
    }
    out.insert(out.end(), open_records.begin(), open_records.end());
    if (out.size() > want) {
        out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(out.size() - want));
    }
    return out;
}

void CompressedRecordLog::clear() {
    open_size_ = 0;
    open_records_ = 0;
    pool_.clear();
    sealed_records_ = 0;
}

size_t CompressedRecordLog::allocated_bytes() const {
    return open_.size() + pool_.capacity_bytes() + pool_.slot_bytes() +
           lz4_state_.size() * sizeof(uint64_t);
}

} // namespace helix
