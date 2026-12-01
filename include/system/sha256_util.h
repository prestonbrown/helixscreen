// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace helix {

/// SHA-256 over data fed in pieces, for a stream too large to hold at once.
class Sha256Hasher {
  public:
    Sha256Hasher();

    void update(const void* data, std::size_t len);

    /// Lowercase hex digest of everything fed so far. Ends the hash: call it once.
    std::string hex_digest();

  private:
    std::uint32_t state_[8];
    std::uint64_t count_;
    unsigned char buf_[64];
};

/// Compute SHA256 hex digest of a file. Returns an empty string when the file
/// cannot be opened or a read of it fails.
std::string compute_file_sha256(const std::string& file_path);

/// Lowercase hex SHA256 digest of `data`.
std::string sha256_hex(std::string_view data);

} // namespace helix
