// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/release_signature.h"

#include "monocypher-ed25519.h"
#include "monocypher.h"

// The options the library was built with (PQ_CFLAGS): ML-DSA-87, verify only.
#ifndef MLD_CONFIG_FILE
#define MLD_CONFIG_FILE "mldsa-native/helix_mldsa_config.h"
#endif
#include "mldsa-native/mldsa/mldsa_native.h"
#include "slhdsa-c/slh_dsa.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::release_signature {

namespace {

// minisign's binary layouts: a public key is algorithm(2) + key id(8) + Ed25519 key(32); a
// signature line is algorithm(2) + key id(8) + Ed25519 signature(64).
constexpr size_t kAlgLen = 2;
constexpr size_t kKeyIdLen = 8;
constexpr size_t kEdKeyLen = 32;
constexpr size_t kEdSigLen = 64;
constexpr size_t kPubKeyLen = kAlgLen + kKeyIdLen + kEdKeyLen;
constexpr size_t kSigLen = kAlgLen + kKeyIdLen + kEdSigLen;
constexpr size_t kPrehashLen = 64; // BLAKE2b-512

constexpr std::string_view kUntrustedPrefix = "untrusted comment: ";
constexpr std::string_view kTrustedPrefix = "trusted comment: ";

int b64_value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

// Strict padded base64. Local rather than hv::Base64Decode because the ESP32 image compiles
// this file and has no libhv.
std::optional<std::vector<uint8_t>> b64_decode(std::string_view in) {
    if (in.empty() || in.size() % 4 != 0)
        return std::nullopt;
    std::vector<uint8_t> out;
    out.reserve(in.size() / 4 * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        const bool last = i + 4 == in.size();
        int v[4];
        int pad = 0;
        for (size_t k = 0; k < 4; ++k) {
            const char c = in[i + k];
            if (c == '=' && last && k >= 2) {
                v[k] = 0;
                ++pad;
                continue;
            }
            if (pad > 0)
                return std::nullopt; // data after padding
            v[k] = b64_value(c);
            if (v[k] < 0)
                return std::nullopt;
        }
        const uint32_t n = (static_cast<uint32_t>(v[0]) << 18) |
                           (static_cast<uint32_t>(v[1]) << 12) |
                           (static_cast<uint32_t>(v[2]) << 6) | static_cast<uint32_t>(v[3]);
        out.push_back(static_cast<uint8_t>(n >> 16));
        if (pad < 2)
            out.push_back(static_cast<uint8_t>(n >> 8));
        if (pad < 1)
            out.push_back(static_cast<uint8_t>(n));
    }
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

// Lines of @p text without their '\n' or "\r\n" terminators.
std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        lines.push_back(line);
        if (nl == std::string_view::npos)
            break;
        text.remove_prefix(nl + 1);
    }
    return lines;
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.substr(0, prefix.size()) == prefix;
}

// The key line of a .pub file's text, or the text itself when it is a bare key line.
std::string_view public_key_line(std::string_view text) {
    const auto lines = split_lines(trim(text));
    if (lines.size() >= 2 && starts_with(lines[0], kUntrustedPrefix))
        return trim(lines[1]);
    return lines.size() == 1 ? trim(lines[0]) : std::string_view{};
}

} // namespace

Verdict verify(std::string_view message, std::string_view minisig, std::string_view public_key) {
    const auto key = b64_decode(public_key_line(public_key));
    if (!key || key->size() != kPubKeyLen || (*key)[0] != 'E' || (*key)[1] != 'd')
        return Verdict::MalformedKey;

    const auto lines = split_lines(trim(minisig));
    if (lines.size() != 4 || !starts_with(lines[0], kUntrustedPrefix) ||
        !starts_with(lines[2], kTrustedPrefix))
        return Verdict::MalformedSignature;
    const auto sig = b64_decode(trim(lines[1]));
    const auto global_sig = b64_decode(trim(lines[3]));
    if (!sig || sig->size() != kSigLen || !global_sig || global_sig->size() != kEdSigLen)
        return Verdict::MalformedSignature;

    if ((*sig)[0] == 'E' && (*sig)[1] == 'd')
        return Verdict::LegacySignature;
    if ((*sig)[0] != 'E' || (*sig)[1] != 'D')
        return Verdict::MalformedSignature;

    for (size_t i = 0; i < kKeyIdLen; ++i) {
        if ((*sig)[kAlgLen + i] != (*key)[kAlgLen + i])
            return Verdict::WrongKey;
    }

    const uint8_t* ed_key = key->data() + kAlgLen + kKeyIdLen;
    const uint8_t* ed_sig = sig->data() + kAlgLen + kKeyIdLen;

    std::array<uint8_t, kPrehashLen> digest{};
    crypto_blake2b(digest.data(), digest.size(), reinterpret_cast<const uint8_t*>(message.data()),
                   message.size());
    if (crypto_ed25519_check(ed_sig, ed_key, digest.data(), digest.size()) != 0)
        return Verdict::BadSignature;

    // The global signature covers the file signature followed by the trusted comment's text.
    const std::string_view comment = lines[2].substr(kTrustedPrefix.size());
    std::vector<uint8_t> signed_comment(ed_sig, ed_sig + kEdSigLen);
    signed_comment.insert(signed_comment.end(), comment.begin(), comment.end());
    if (crypto_ed25519_check(global_sig->data(), ed_key, signed_comment.data(),
                             signed_comment.size()) != 0)
        return Verdict::BadSignature;

    return Verdict::Ok;
}

namespace {

// A post-quantum key line or signature line is algorithm(2) + key id(8) + key or signature.
// The key id is the first 8 bytes of SHA-512(key), so a corrupted key line is refused on parse.
enum class PqAlg { MlDsa87, SlhDsaShake128f };
constexpr PqAlg kPqAlgs[] = {PqAlg::MlDsa87, PqAlg::SlhDsaShake128f};
constexpr size_t kMlDsa87KeyLen = MLDSA87_PUBLICKEYBYTES;
constexpr size_t kMlDsa87SigLen = MLDSA87_BYTES;
constexpr size_t kSlhKeyLen = 32;
constexpr size_t kSlhSigLen = 17088;
constexpr size_t kPqPrehashLen = 64; // SHA-512

constexpr std::string_view kPqTrustedPrefix = "trusted comment: ";

std::string_view pq_tag(PqAlg alg) {
    return alg == PqAlg::MlDsa87 ? "M8" : "S1";
}
size_t pq_key_len(PqAlg alg) {
    return alg == PqAlg::MlDsa87 ? kMlDsa87KeyLen : kSlhKeyLen;
}
size_t pq_sig_len(PqAlg alg) {
    return alg == PqAlg::MlDsa87 ? kMlDsa87SigLen : kSlhSigLen;
}

// The algorithm a decoded key or signature line is tagged with, or none for an unknown tag.
std::optional<PqAlg> pq_alg_of(const std::vector<uint8_t>& line) {
    if (line.size() < kAlgLen)
        return std::nullopt;
    const std::string_view tag(reinterpret_cast<const char*>(line.data()), kAlgLen);
    for (const PqAlg alg : kPqAlgs) {
        if (tag == pq_tag(alg))
            return alg;
    }
    return std::nullopt;
}

struct PqKey {
    PqAlg alg;
    std::vector<uint8_t> line; // tag + key id + key
};

// The keys of one post-quantum .pub text: every line but blank and "untrusted comment:" ones is
// a key line. Nullopt when a line is not a well-formed key of a known algorithm, or when an
// algorithm has no key.
std::optional<std::vector<PqKey>> parse_pq_keys(std::string_view text) {
    std::vector<PqKey> keys;
    for (const std::string_view raw : split_lines(text)) {
        const std::string_view line = trim(raw);
        if (line.empty() || starts_with(line, kUntrustedPrefix))
            continue;
        auto decoded = b64_decode(line);
        if (!decoded)
            return std::nullopt;
        const auto alg = pq_alg_of(*decoded);
        if (!alg || decoded->size() != kAlgLen + kKeyIdLen + pq_key_len(*alg))
            return std::nullopt;
        std::array<uint8_t, kPqPrehashLen> id{};
        crypto_sha512(id.data(), decoded->data() + kAlgLen + kKeyIdLen, pq_key_len(*alg));
        for (size_t i = 0; i < kKeyIdLen; ++i) {
            if ((*decoded)[kAlgLen + i] != id[i])
                return std::nullopt;
        }
        keys.push_back({*alg, std::move(*decoded)});
    }
    for (const PqAlg alg : kPqAlgs) {
        bool found = false;
        for (const PqKey& k : keys)
            found = found || k.alg == alg;
        if (!found)
            return std::nullopt;
    }
    return keys;
}

bool pq_check(PqAlg alg, const uint8_t* sig, const uint8_t* msg, size_t msg_len,
              const uint8_t* key) {
    const auto* ctx = reinterpret_cast<const uint8_t*>(kPqContext.data());
    if (alg == PqAlg::MlDsa87)
        return PQCP_MLDSA_NATIVE_MLDSA87_verify(sig, msg, msg_len, ctx, kPqContext.size(), key) ==
               0;
    return slh_verify(msg, msg_len, sig, kSlhSigLen, ctx, kPqContext.size(), key,
                      &slh_dsa_shake_128f) == 1;
}

} // namespace

Verdict verify_pq(std::string_view message, std::string_view pqsig,
                  std::string_view trusted_comment,
                  std::initializer_list<std::string_view> key_sets) {
    std::vector<PqKey> trusted;
    for (const std::string_view set : key_sets) {
        if (trim(set).empty())
            continue;
        auto keys = parse_pq_keys(set);
        if (!keys)
            return Verdict::MalformedPqKey;
        trusted.insert(trusted.end(), keys->begin(), keys->end());
    }
    if (trusted.empty())
        return Verdict::MalformedPqKey;

    const auto lines = split_lines(trim(pqsig));
    if (lines.empty() || trim(pqsig).empty())
        return Verdict::MissingPqSignature;
    if (lines.size() < 2 || !starts_with(lines[0], kUntrustedPrefix) ||
        !starts_with(lines[1], kPqTrustedPrefix))
        return Verdict::MalformedPqSignature;
    if (lines[1].substr(kPqTrustedPrefix.size()) != trusted_comment)
        return Verdict::PqCommentMismatch;

    // One signature line per algorithm; a line with an unknown tag is left for a later client.
    std::optional<std::vector<uint8_t>> sig_of[std::size(kPqAlgs)];
    for (size_t i = 2; i < lines.size(); ++i) {
        auto decoded = b64_decode(trim(lines[i]));
        if (!decoded)
            return Verdict::MalformedPqSignature;
        const auto alg = pq_alg_of(*decoded);
        if (!alg)
            continue;
        auto& slot = sig_of[static_cast<size_t>(*alg)];
        if (slot || decoded->size() != kAlgLen + kKeyIdLen + pq_sig_len(*alg))
            return Verdict::MalformedPqSignature;
        slot = std::move(*decoded);
    }
    for (const auto& sig : sig_of) {
        if (!sig)
            return Verdict::MissingPqSignature;
    }

    // The signed message: SHA-512 of the file, then the trusted comment.
    std::vector<uint8_t> signed_msg(kPqPrehashLen);
    crypto_sha512(signed_msg.data(), reinterpret_cast<const uint8_t*>(message.data()),
                  message.size());
    signed_msg.insert(signed_msg.end(), trusted_comment.begin(), trusted_comment.end());

    for (const PqAlg alg : kPqAlgs) {
        const std::vector<uint8_t>& sig = *sig_of[static_cast<size_t>(alg)];
        const PqKey* key = nullptr;
        for (const PqKey& k : trusted) {
            if (k.alg == alg && std::equal(sig.begin() + kAlgLen, sig.begin() + kAlgLen + kKeyIdLen,
                                           k.line.begin() + kAlgLen))
                key = &k;
        }
        if (!key)
            return Verdict::WrongKey;
        if (!pq_check(alg, sig.data() + kAlgLen + kKeyIdLen, signed_msg.data(), signed_msg.size(),
                      key->line.data() + kAlgLen + kKeyIdLen))
            return Verdict::BadSignature;
    }
    return Verdict::Ok;
}

namespace {

// The trusted comment of @p minisig, a signature verify() accepted.
std::string_view trusted_comment(std::string_view minisig) {
    const auto lines = split_lines(trim(minisig));
    if (lines.size() != 4)
        return {};
    return lines[2].substr(kTrustedPrefix.size());
}

// Whether the trusted comment of @p minisig is exactly `file:manifest.json channel:<channel>`,
// the comment every channel manifest is signed with.
bool trusted_comment_names_channel(std::string_view minisig, std::string_view channel) {
    const std::string_view comment = trusted_comment(minisig);
    constexpr std::string_view kExpectedPrefix = "file:manifest.json channel:";
    return starts_with(comment, kExpectedPrefix) &&
           comment.substr(kExpectedPrefix.size()) == channel;
}

// Whether the comma-separated @p list names @p channel as one whole entry.
bool channel_list_names(std::string_view list, std::string_view channel) {
    while (true) {
        const size_t comma = list.find(',');
        if (list.substr(0, comma) == channel)
            return true;
        if (comma == std::string_view::npos)
            return false;
        list.remove_prefix(comma + 1);
    }
}

// verify() by keys.release, or by keys.dev when @p channel is the dev channel; then verify_pq()
// by keys.release_pq, plus keys.dev_pq on the dev channel, over the same trusted comment.
Verdict verify_for_channel(std::string_view message, const Signatures& sigs,
                           std::string_view channel, const ChannelKeys& keys) {
    const bool dev = channel == kDevChannel;
    Verdict verdict = verify(message, sigs.minisig, keys.release);
    if (verdict == Verdict::WrongKey && dev && !keys.dev.empty()) {
        verdict = verify(message, sigs.minisig, keys.dev);
        if (verdict == Verdict::MalformedKey)
            verdict = Verdict::MalformedDevKey;
    }
    if (verdict != Verdict::Ok)
        return verdict;
    const std::string_view comment = trusted_comment(sigs.minisig);
    return dev ? verify_pq(message, sigs.pqsig, comment, {keys.release_pq, keys.dev_pq})
               : verify_pq(message, sigs.pqsig, comment, {keys.release_pq});
}

} // namespace

Verdict verify_channel_manifest(std::string_view message, const Signatures& sigs,
                                std::string_view channel, const ChannelKeys& keys) {
    const Verdict verdict = verify_for_channel(message, sigs, channel, keys);
    if (verdict != Verdict::Ok)
        return verdict;
    return trusted_comment_names_channel(sigs.minisig, channel) ? Verdict::Ok
                                                                : Verdict::WrongChannel;
}

Verdict verify_release_manifest(std::string_view message, const Signatures& sigs,
                                std::string_view tag, std::string_view channel,
                                const ChannelKeys& keys) {
    const Verdict verdict = verify_for_channel(message, sigs, channel, keys);
    if (verdict != Verdict::Ok)
        return verdict;
    std::string_view comment = trusted_comment(sigs.minisig);
    constexpr std::string_view kFilePrefix = "file:release-manifest.json tag:";
    constexpr std::string_view kChannelsField = " channels:";
    if (tag.empty() || !starts_with(comment, kFilePrefix))
        return Verdict::WrongRelease;
    comment.remove_prefix(kFilePrefix.size());
    if (!starts_with(comment, tag) || !starts_with(comment.substr(tag.size()), kChannelsField))
        return Verdict::WrongRelease;
    comment.remove_prefix(tag.size() + kChannelsField.size());
    return channel_list_names(comment, channel) ? Verdict::Ok : Verdict::WrongChannel;
}

const char* describe(Verdict v) {
    switch (v) {
    case Verdict::Ok:
        return "signature verified";
    case Verdict::MalformedDevKey:
        return "the dev-channel public key is malformed";
    case Verdict::MalformedKey:
        return "the release public key is malformed";
    case Verdict::MalformedSignature:
        return "the signature file is malformed";
    case Verdict::LegacySignature:
        return "the signature is not prehashed (legacy minisign)";
    case Verdict::WrongKey:
        return "signed with a key this channel does not trust";
    case Verdict::BadSignature:
        return "the signature does not match the manifest";
    case Verdict::WrongChannel:
        return "the signature was made for another channel";
    case Verdict::WrongRelease:
        return "the signature was made for another release";
    case Verdict::MalformedPqKey:
        return "the post-quantum public keys are malformed";
    case Verdict::MissingPqSignature:
        return "the manifest has no post-quantum signature";
    case Verdict::MalformedPqSignature:
        return "the post-quantum signature file is malformed";
    case Verdict::PqCommentMismatch:
        return "the two signature files were made for different manifests";
    }
    return "unknown signature verdict";
}

} // namespace helix::release_signature
