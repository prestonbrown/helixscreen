// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "system/record_ring.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace helix {

/**
 * @brief FIFO of byte records, kept LZ4-compressed in sealed chunks
 *
 * New records go into an uncompressed chunk. When the next record does not
 * fit, that chunk is sealed: compressed into a pool of compressed chunks, and
 * the oldest sealed chunks are evicted, whole, to make room. Every buffer is
 * allocated up front (the open chunk, the pool and the LZ4 state), so an
 * append never allocates; reading decompresses into memory the reader owns.
 *
 * The log keeps at least @p min_records records while the pool has room for
 * them: a sealed chunk is evicted for the record count only once the records
 * after it already reach @p min_records.
 *
 * Not thread-safe; the owner serializes access.
 */
class CompressedRecordLog {
  public:
    /// @param chunk_bytes  Open chunk size; also the largest record
    /// @param pool_bytes   Compressed pool size, raised to fit at least two
    ///                     sealed chunks however badly they compress
    CompressedRecordLog(size_t min_records, size_t chunk_bytes, size_t pool_bytes);

    /// Append one record, the concatenation of @p parts. A record longer than
    /// max_record_bytes() is cut off there.
    void append(std::initializer_list<std::string_view> parts);

    /// The newest record, writable in place, or empty when there is none. It
    /// is always in the open chunk.
    char* newest();
    size_t newest_size() const;

    /// The newest @p max_records records (0 means all), oldest first. The views
    /// point into @p storage, which this call fills, and into the open chunk,
    /// so they last until the next append or clear().
    std::vector<std::string_view> tail(size_t max_records, std::vector<std::string>& storage) const;

    size_t size() const {
        return sealed_records_ + open_records_;
    }
    void clear();

    size_t max_record_bytes() const {
        return open_.size() - kLengthBytes;
    }
    /// Bytes allocated up front: the open chunk, the pool and the LZ4 state.
    size_t allocated_bytes() const;
    size_t sealed_chunks() const {
        return pool_.size();
    }

  private:
    static constexpr size_t kLengthBytes = sizeof(uint32_t);

    struct ChunkInfo {
        uint32_t raw_size = 0;
        uint32_t records = 0;
    };

    void seal();
    void evict_for_record_count();
    void recount_sealed();
    static void split(std::string_view chunk, std::vector<std::string_view>& out);

    size_t min_records_;
    std::vector<char> open_;
    size_t open_size_ = 0;
    size_t open_records_ = 0;
    size_t newest_offset_ = 0;
    RecordRing<ChunkInfo> pool_;
    size_t sealed_records_ = 0;
    std::vector<uint64_t> lz4_state_;
};

} // namespace helix
