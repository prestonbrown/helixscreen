// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "minisign_test_key.h"
#include "monocypher-ed25519.h"
#include "slhdsa-c/slh_dsa.h"
#include "system/release_signature.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

// The tests' own ML-DSA-87 build with signing (mk/tests.mk, mldsa_test_signer_config.h).
extern "C" {
int HELIX_TEST_MLDSA87_keypair_internal(uint8_t pk[2592], uint8_t sk[4896], const uint8_t seed[32]);
int HELIX_TEST_MLDSA87_signature_internal(uint8_t sig[4627], const uint8_t* m, size_t mlen,
                                          const uint8_t* pre, size_t prelen, const uint8_t rnd[32],
                                          const uint8_t sk[4896], int externalmu);
}

namespace helix::test {

/// A throwaway post-quantum key pair made in the test from a fixed seed: an ML-DSA-87 and an
/// SLH-DSA-SHAKE-128f key, signing `.pqsig` files as scripts/sign-release-manifest.sh does.
class PqTestKey {
  public:
    explicit PqTestKey(uint8_t seed_byte) : seed_byte_(seed_byte) {
        std::array<uint8_t, 32> seed{};
        seed.fill(seed_byte);
        HELIX_TEST_MLDSA87_keypair_internal(ml_pk_.data(), ml_sk_.data(), seed.data());
        std::array<uint8_t, 16> part{};
        part.fill(static_cast<uint8_t>(seed_byte ^ 0xa5));
        slh_keygen_internal(slh_sk_.data(), slh_pk_.data(), part.data(), part.data(), part.data(),
                            &slh_dsa_shake_128f);
    }

    /// The text of the post-quantum .pub file: one key line per algorithm.
    std::string pub() const {
        return "untrusted comment: test post-quantum keys\n" +
               line("M8", ml_pk_.data(), ml_pk_.size(), ml_pk_.data(), ml_pk_.size()) + "\n" +
               line("S1", slh_pk_.data(), slh_pk_.size(), slh_pk_.data(), slh_pk_.size()) + "\n";
    }

    /// The text of the .pqsig file over @p message with @p trusted as its trusted comment.
    /// SLH-DSA-128f takes about 20 ms to sign, so each signature is made once per test run.
    std::string sign(const std::string& message, const std::string& trusted) const {
        static std::map<std::tuple<uint8_t, std::string, std::string>, std::string> made;
        auto& out = made[{seed_byte_, message, trusted}];
        if (out.empty())
            out = make_signature(message, trusted);
        return out;
    }

  private:
    std::string make_signature(const std::string& message, const std::string& trusted) const {
        std::vector<uint8_t> msg(64);
        crypto_sha512(msg.data(), reinterpret_cast<const uint8_t*>(message.data()), message.size());
        msg.insert(msg.end(), trusted.begin(), trusted.end());
        const auto ctx = release_signature::kPqContext;

        std::vector<uint8_t> pre{0, static_cast<uint8_t>(ctx.size())};
        pre.insert(pre.end(), ctx.begin(), ctx.end());
        std::array<uint8_t, 32> rnd{};
        std::array<uint8_t, 4627> ml_sig{};
        HELIX_TEST_MLDSA87_signature_internal(ml_sig.data(), msg.data(), msg.size(), pre.data(),
                                              pre.size(), rnd.data(), ml_sk_.data(), 0);

        std::vector<uint8_t> slh_sig(17088);
        slh_sign(slh_sig.data(), msg.data(), msg.size(),
                 reinterpret_cast<const uint8_t*>(ctx.data()), ctx.size(), slh_sk_.data(), nullptr,
                 &slh_dsa_shake_128f);

        return "untrusted comment: signatures from a test key\ntrusted comment: " + trusted + "\n" +
               line("M8", ml_pk_.data(), ml_pk_.size(), ml_sig.data(), ml_sig.size()) + "\n" +
               line("S1", slh_pk_.data(), slh_pk_.size(), slh_sig.data(), slh_sig.size()) + "\n";
    }

    // base64 of tag + key id (SHA-512 of @p key, first 8 bytes) + @p body.
    static std::string line(const char* tag, const uint8_t* key, size_t key_len,
                            const uint8_t* body, size_t body_len) {
        std::array<uint8_t, 64> id{};
        crypto_sha512(id.data(), key, key_len);
        std::vector<uint8_t> raw{static_cast<uint8_t>(tag[0]), static_cast<uint8_t>(tag[1])};
        raw.insert(raw.end(), id.begin(), id.begin() + 8);
        raw.insert(raw.end(), body, body + body_len);
        return minisign_b64(raw.data(), raw.size());
    }

    uint8_t seed_byte_;
    std::array<uint8_t, 2592> ml_pk_{};
    std::array<uint8_t, 4896> ml_sk_{};
    std::array<uint8_t, 32> slh_pk_{};
    std::array<uint8_t, 64> slh_sk_{};
};

/// A release key as clients trust it: the minisign key and the post-quantum pair, signing both
/// signature files at once.
class ReleaseTestKey {
  public:
    explicit ReleaseTestKey(uint8_t seed_byte) : ed_(seed_byte), pq_(seed_byte) {}

    std::string pub() const {
        return ed_.pub();
    }
    std::string pq_pub() const {
        return pq_.pub();
    }

    /// Both signature files' texts over @p message with @p trusted as their trusted comment.
    struct Signed {
        std::string minisig;
        std::string pqsig;
        operator release_signature::Signatures() const {
            return {minisig, pqsig};
        }
    };
    Signed sign(const std::string& message, const std::string& trusted) const {
        return {ed_.sign(message, trusted), pq_.sign(message, trusted)};
    }

    const MinisignTestKey& ed() const {
        return ed_;
    }
    const PqTestKey& pq() const {
        return pq_;
    }

  private:
    MinisignTestKey ed_;
    PqTestKey pq_;
};

} // namespace helix::test
