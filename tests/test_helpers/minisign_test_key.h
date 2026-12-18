// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "monocypher-ed25519.h"
#include "monocypher.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace helix::test {

/// Standard base64 with padding, as minisign writes keys and signatures.
inline std::string minisign_b64(const uint8_t* data, size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t n = (uint32_t{data[i]} << 16) |
                           (i + 1 < len ? uint32_t{data[i + 1]} << 8 : 0) |
                           (i + 2 < len ? uint32_t{data[i + 2]} : 0);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += i + 1 < len ? kAlphabet[(n >> 6) & 63] : '=';
        out += i + 2 < len ? kAlphabet[n & 63] : '=';
    }
    return out;
}

/// A throwaway minisign key made in the test from a fixed seed, signing as `minisign -S` does
/// (prehashed, algorithm "ED").
class MinisignTestKey {
  public:
    explicit MinisignTestKey(uint8_t seed_byte) {
        std::array<uint8_t, 32> seed{};
        seed.fill(seed_byte);
        crypto_ed25519_key_pair(secret_.data(), public_.data(), seed.data());
        id_.fill(static_cast<uint8_t>(seed_byte ^ 0x5a));
    }

    /// The base64 key line of the .pub file.
    std::string pub() const {
        std::vector<uint8_t> raw{'E', 'd'};
        raw.insert(raw.end(), id_.begin(), id_.end());
        raw.insert(raw.end(), public_.begin(), public_.end());
        return minisign_b64(raw.data(), raw.size());
    }

    /// The text of the .minisig file over @p message with @p trusted as its trusted comment.
    std::string sign(const std::string& message, const std::string& trusted) const {
        std::array<uint8_t, 64> digest{};
        crypto_blake2b(digest.data(), digest.size(),
                       reinterpret_cast<const uint8_t*>(message.data()), message.size());
        std::array<uint8_t, 64> sig{};
        crypto_ed25519_sign(sig.data(), secret_.data(), digest.data(), digest.size());

        std::vector<uint8_t> sig_line{'E', 'D'};
        sig_line.insert(sig_line.end(), id_.begin(), id_.end());
        sig_line.insert(sig_line.end(), sig.begin(), sig.end());

        std::vector<uint8_t> signed_comment(sig.begin(), sig.end());
        signed_comment.insert(signed_comment.end(), trusted.begin(), trusted.end());
        std::array<uint8_t, 64> global{};
        crypto_ed25519_sign(global.data(), secret_.data(), signed_comment.data(),
                            signed_comment.size());

        return "untrusted comment: signature from a test key\n" +
               minisign_b64(sig_line.data(), sig_line.size()) + "\ntrusted comment: " + trusted +
               "\n" + minisign_b64(global.data(), global.size()) + "\n";
    }

  private:
    std::array<uint8_t, 64> secret_{};
    std::array<uint8_t, 32> public_{};
    std::array<uint8_t, 8> id_{};
};

} // namespace helix::test
