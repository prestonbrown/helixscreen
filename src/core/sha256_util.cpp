// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/sha256_util.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace helix {

// Minimal portable SHA-256 implementation (public domain)
// Based on RFC 6234 / FIPS 180-4

namespace {

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline uint32_t rotr(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

inline uint32_t ch(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (~x & z);
}

inline uint32_t maj(uint32_t x, uint32_t y, uint32_t z) {
    return (x & y) ^ (x & z) ^ (y & z);
}

inline uint32_t sigma0(uint32_t x) {
    return rotr(x, 2) ^ rotr(x, 13) ^ rotr(x, 22);
}

inline uint32_t sigma1(uint32_t x) {
    return rotr(x, 6) ^ rotr(x, 11) ^ rotr(x, 25);
}

inline uint32_t gamma0(uint32_t x) {
    return rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3);
}

inline uint32_t gamma1(uint32_t x) {
    return rotr(x, 17) ^ rotr(x, 19) ^ (x >> 10);
}

static void sha256_transform(uint32_t state[8], const unsigned char block[64]) {
    uint32_t W[64];
    for (int i = 0; i < 16; ++i) {
        W[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
        W[i] = gamma1(W[i - 2]) + W[i - 7] + gamma0(W[i - 15]) + W[i - 16];
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = h + sigma1(e) + ch(e, f, g) + K256[i] + W[i];
        uint32_t t2 = sigma0(a) + maj(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

std::string to_hex(const unsigned char hash[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex(64, '0');
    for (int i = 0; i < 32; ++i) {
        hex[i * 2] = kHex[hash[i] >> 4];
        hex[i * 2 + 1] = kHex[hash[i] & 0xF];
    }
    return hex;
}

} // anonymous namespace

Sha256Hasher::Sha256Hasher()
    : state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
             0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19},
      count_(0), buf_{} {}

void Sha256Hasher::update(const void* data_in, size_t len) {
    const auto* data = static_cast<const unsigned char*>(data_in);
    size_t buf_len = static_cast<size_t>(count_ % 64);
    count_ += len;

    if (buf_len > 0) {
        size_t fill = 64 - buf_len;
        if (len < fill) {
            std::memcpy(buf_ + buf_len, data, len);
            return;
        }
        std::memcpy(buf_ + buf_len, data, fill);
        sha256_transform(state_, buf_);
        data += fill;
        len -= fill;
    }

    while (len >= 64) {
        sha256_transform(state_, data);
        data += 64;
        len -= 64;
    }

    if (len > 0) {
        std::memcpy(buf_, data, len);
    }
}

std::string Sha256Hasher::hex_digest() {
    uint64_t total_bits = count_ * 8;
    size_t buf_len = static_cast<size_t>(count_ % 64);

    buf_[buf_len++] = 0x80;
    if (buf_len > 56) {
        std::memset(buf_ + buf_len, 0, 64 - buf_len);
        sha256_transform(state_, buf_);
        buf_len = 0;
    }
    std::memset(buf_ + buf_len, 0, 56 - buf_len);

    for (int i = 0; i < 8; ++i) {
        buf_[56 + i] = static_cast<unsigned char>(total_bits >> (56 - i * 8));
    }
    sha256_transform(state_, buf_);

    unsigned char hash[32];
    for (int i = 0; i < 8; ++i) {
        hash[i * 4] = static_cast<unsigned char>(state_[i] >> 24);
        hash[i * 4 + 1] = static_cast<unsigned char>(state_[i] >> 16);
        hash[i * 4 + 2] = static_cast<unsigned char>(state_[i] >> 8);
        hash[i * 4 + 3] = static_cast<unsigned char>(state_[i]);
    }
    return to_hex(hash);
}

std::string sha256_hex(std::string_view data) {
    Sha256Hasher hasher;
    hasher.update(data.data(), data.size());
    return hasher.hex_digest();
}

std::string compute_file_sha256(const std::string& file_path) {
    FILE* f = std::fopen(file_path.c_str(), "rb");
    if (!f)
        return {};

    Sha256Hasher hasher;
    unsigned char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        hasher.update(buf, n);
    }
    // A read that failed hashed a prefix of the file, which is no digest of it.
    const bool read_failed = std::ferror(f) != 0;
    std::fclose(f);
    if (read_failed) {
        return {};
    }

    return hasher.hex_digest();
}

} // namespace helix
