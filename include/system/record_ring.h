// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string_view>
#include <vector>

namespace helix {

/**
 * @brief FIFO of variable-length text records in one preallocated byte buffer
 *
 * Bounded twice: at most @p max_records records, and their text together fits
 * in @p capacity_bytes. Appending evicts the oldest records until the new one
 * fits, so memory is exactly the two buffers allocated up front, whatever the
 * records hold, and an append never allocates. A record's text is contiguous,
 * so text() is a plain view.
 *
 * Each record carries a @p Meta value alongside its text. Not thread-safe; the
 * owner serializes access.
 */
template <typename Meta> class RecordRing {
  public:
    RecordRing(size_t max_records, size_t capacity_bytes)
        : slots_(std::max<size_t>(max_records, 1)), bytes_(std::max<size_t>(capacity_bytes, 1)) {}

    size_t size() const {
        return count_;
    }
    bool empty() const {
        return count_ == 0;
    }
    size_t max_records() const {
        return slots_.size();
    }
    size_t capacity_bytes() const {
        return bytes_.size();
    }
    /// Bytes the per-record slots take, allocated up front like the buffer.
    size_t slot_bytes() const {
        return slots_.size() * sizeof(Slot);
    }

    /// Record @p i, oldest first.
    const Meta& meta(size_t i) const {
        return slot(i).meta;
    }
    Meta& meta(size_t i) {
        return slots_[(head_ + i) % slots_.size()].meta;
    }
    std::string_view text(size_t i) const {
        const Slot& s = slot(i);
        return {bytes_.data() + s.offset, s.length};
    }

    /**
     * @brief Append one record whose text is @p parts concatenated
     *
     * Text beyond the byte capacity is cut off. Evicts the oldest records
     * until the record fits.
     */
    void push_back(const Meta& m, std::initializer_list<std::string_view> parts) {
        size_t length = 0;
        for (std::string_view p : parts) {
            length += p.size();
        }
        length = std::min(length, bytes_.size());
        // Every record reserves at least one byte, so the records inside one
        // segment of the buffer sit at strictly increasing offsets.
        const size_t reserved = std::max<size_t>(length, 1);

        if (count_ == slots_.size()) {
            pop_front();
        }
        const size_t offset = make_room(reserved);

        size_t at = offset;
        size_t left = length;
        for (std::string_view p : parts) {
            const size_t n = std::min(p.size(), left);
            if (n > 0) {
                std::memcpy(bytes_.data() + at, p.data(), n);
            }
            at += n;
            left -= n;
        }
        write_ = offset + reserved;

        Slot& s = slots_[(head_ + count_) % slots_.size()];
        s.meta = m;
        s.offset = static_cast<uint32_t>(offset);
        s.length = static_cast<uint32_t>(length);
        ++count_;
    }

    /// Contiguous room at the back of the buffer, from reserve_back().
    struct Room {
        char* data = nullptr;
        size_t size = 0;
    };

    /**
     * @brief Make room for a record whose length is known only once written
     *
     * Evicts the oldest records until @p at_least bytes are free in one run,
     * and returns that run in full: it may be longer. Write the record into
     * it, then commit_back() its real length. Nothing else may touch the ring
     * in between. @p at_least is capped at the byte capacity.
     */
    Room reserve_back(size_t at_least) {
        if (count_ == slots_.size()) {
            pop_front();
        }
        const size_t reserved = std::min(std::max<size_t>(at_least, 1), bytes_.size());
        const size_t offset = make_room(reserved);
        const size_t end = count_ > 0 && wrapped_ ? read_ : bytes_.size();
        pending_offset_ = offset;
        return {bytes_.data() + offset, end - offset};
    }

    /// Commits the record reserve_back() made room for, @p length bytes long.
    void commit_back(const Meta& m, size_t length) {
        const size_t offset = pending_offset_;
        write_ = offset + std::max<size_t>(length, 1);

        Slot& s = slots_[(head_ + count_) % slots_.size()];
        s.meta = m;
        s.offset = static_cast<uint32_t>(offset);
        s.length = static_cast<uint32_t>(length);
        ++count_;
    }

    void pop_front() {
        if (count_ == 0) {
            return;
        }
        const Slot& s = slots_[head_];
        const size_t end = s.offset + std::max<size_t>(s.length, 1);
        head_ = (head_ + 1) % slots_.size();
        --count_;
        if (count_ == 0) {
            reset_bytes();
            return;
        }
        read_ = end;
        if (wrapped_ && read_ >= wrap_end_) {
            // The last record before the wrap point left; the oldest is now at 0.
            read_ = 0;
            wrapped_ = false;
        }
    }

    void clear() {
        head_ = 0;
        count_ = 0;
        reset_bytes();
    }

  private:
    struct Slot {
        Meta meta{};
        uint32_t offset = 0;
        uint32_t length = 0;
    };

    const Slot& slot(size_t i) const {
        return slots_[(head_ + i) % slots_.size()];
    }

    void reset_bytes() {
        read_ = 0;
        write_ = 0;
        wrap_end_ = 0;
        wrapped_ = false;
    }

    // The bytes in use run from read_ to write_ (not wrapped), or from read_
    // to wrap_end_ and then from 0 to write_ (wrapped). Returns the offset a
    // record of @p reserved bytes goes to, evicting until it fits.
    size_t make_room(size_t reserved) {
        for (;;) {
            if (count_ == 0) {
                reset_bytes();
                return 0;
            }
            if (!wrapped_) {
                if (reserved <= bytes_.size() - write_) {
                    return write_;
                }
                if (reserved <= read_) {
                    // Written data now continues at the front, so a reservation
                    // nobody commits leaves the ring consistent.
                    wrap_end_ = write_;
                    write_ = 0;
                    wrapped_ = true;
                    return 0;
                }
            } else if (reserved <= read_ - write_) {
                return write_;
            }
            pop_front();
        }
    }

    std::vector<Slot> slots_;
    std::vector<char> bytes_;
    size_t head_ = 0;
    size_t count_ = 0;
    size_t read_ = 0;
    size_t write_ = 0;
    size_t wrap_end_ = 0;
    size_t pending_offset_ = 0;
    bool wrapped_ = false;
};

} // namespace helix
