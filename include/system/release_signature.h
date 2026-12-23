// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <initializer_list>
#include <string_view>

/// Checks the signatures on release manifests (docs/devel/RELEASE_SIGNING.md).
///
/// A manifest is accepted only when three signatures verify, each by a key the channel trusts:
/// the minisign `.minisig` (Ed25519) and the two lines of its `.pqsig`, ML-DSA-87 and
/// SLH-DSA-SHAKE-128f. A forger has to break elliptic curves, lattices and SHAKE-256 at once.
///
/// Only prehashed minisign signatures (`minisign -S -H`, algorithm "ED": Ed25519 over the
/// BLAKE2b-512 of the file) are accepted; a legacy signature over the raw file is refused, as the
/// release workflow and the easy installer refuse it. The trusted comment's global signature is
/// checked too, so a comment cannot be swapped onto someone else's signature. Both `.pqsig`
/// signatures cover the SHA-512 of the file followed by the trusted comment, which must be the
/// `.minisig`'s comment exactly.
namespace helix::release_signature {

/// The base64 key line of `.github/release-minisign.pub`, the public half of the offline
/// release key the release workflow signs every channel manifest with. A test pins the two
/// equal.
inline constexpr std::string_view kReleasePublicKey =
    "RWRXImmr5YYfqd5aaV48WN+50k5e83NgKuEtxECC6agLUBkXG7t7AH9S";

/// The dev-channel key: alpha releases are signed with it so they publish without a
/// reviewer. Trusted on the dev channel only, never on stable or beta. A test pins it equal
/// to `.github/release-minisign-dev.pub`.
inline constexpr std::string_view kDevPublicKey =
    "RWQ5WGSrpMb3A20ZeKsMXemkvV0Cbbhtf2H+IecKhyrn/ln5w3zhM0tv";

/// The text of `.github/release-pq.pub`: the release key's post-quantum halves, one key line per
/// algorithm (ML-DSA-87, SLH-DSA-SHAKE-128f). A test pins the two equal.
inline constexpr std::string_view kReleasePqKeys = "";

/// The text of `.github/release-pq-dev.pub`, the dev key's post-quantum halves, trusted on the
/// dev channel only. A test pins the two equal.
inline constexpr std::string_view kDevPqKeys = "";

/// The keys a channel manifest may be signed with: @c release and @c release_pq on every
/// channel, @c dev and @c dev_pq on the dev channel only. An empty dev key trusts no second key.
/// Each @c *_pq is the text of a `.pub` file holding one key line per post-quantum algorithm.
struct ChannelKeys {
    std::string_view release;
    std::string_view dev;
    std::string_view release_pq;
    std::string_view dev_pq;
};

/// The keys this build trusts.
inline constexpr ChannelKeys kTrustedKeys{kReleasePublicKey, kDevPublicKey, kReleasePqKeys,
                                          kDevPqKeys};

/// A manifest's two signature files, as fetched: `<manifest>.minisig` and `<manifest>.pqsig`.
struct Signatures {
    std::string_view minisig;
    std::string_view pqsig;
};

/// The suffix of the post-quantum signature file published beside every signed manifest.
inline constexpr std::string_view kPqSignatureSuffix = ".pqsig";

/// The FIPS 204/205 context string every `.pqsig` signature is made with, so a signature made
/// for a release manifest is valid nowhere else.
inline constexpr std::string_view kPqContext = "helixscreen-release-v1";

/// The channel whose manifest is signed with the dev key as well as the release key.
inline constexpr std::string_view kDevChannel = "dev";

enum class Verdict {
    Ok,
    MalformedKey,         ///< the public key is not a minisign Ed25519 key
    MalformedDevKey,      ///< verify_channel_manifest(): the dev key is not a minisign Ed25519 key
    MalformedSignature,   ///< not the four-line .minisig layout, or bad base64 or lengths
    LegacySignature,      ///< signed without -H; refused
    WrongKey,             ///< signed by a key other than the one given
    BadSignature,         ///< the message or the trusted comment does not match the signature
    WrongChannel,         ///< the trusted comment does not name the channel checking it
    WrongRelease,         ///< verify_release_manifest(): signed for another tag, or not a
                          ///< per-release manifest
    MalformedPqKey,       ///< a trusted post-quantum key set lacks an algorithm or is not key lines
    MissingPqSignature,   ///< no `.pqsig`, or one without a line for every required algorithm
    MalformedPqSignature, ///< not the `.pqsig` layout, bad base64 or lengths, a repeated line
    PqCommentMismatch,    ///< the `.pqsig` and the `.minisig` sign different trusted comments
};

/// Whether @p minisig (the text of a .minisig file) is a valid prehashed signature over
/// @p message by @p public_key (the base64 key line of a minisign .pub file, or the whole
/// file's text).
Verdict verify(std::string_view message, std::string_view minisig, std::string_view public_key);

/// Whether @p pqsig (the text of a .pqsig file) carries a valid ML-DSA-87 and a valid
/// SLH-DSA-SHAKE-128f signature over @p message and @p trusted_comment, each by a key in one of
/// @p key_sets (texts of post-quantum `.pub` files; an empty one is skipped). Every non-empty
/// set must hold a key for each algorithm.
Verdict verify_pq(std::string_view message, std::string_view pqsig,
                  std::string_view trusted_comment,
                  std::initializer_list<std::string_view> key_sets);

/// Whether @p sigs are valid signatures over the manifest of @p channel ("stable", "beta",
/// "dev"): by keys.release and keys.release_pq on any channel, or keys.dev and keys.dev_pq on the
/// dev channel only, and with a trusted comment that is exactly
/// `file:manifest.json channel:<channel>`, so a manifest signed for one channel is refused on
/// another.
Verdict verify_channel_manifest(std::string_view message, const Signatures& sigs,
                                std::string_view channel, const ChannelKeys& keys);

/// The name of the per-release manifest attached to each GitHub release beside its zips,
/// with its signatures as `<name>.minisig` and `<name>.pqsig`.
inline constexpr std::string_view kReleaseManifestFile = "release-manifest.json";

/// Whether @p sigs are valid signatures over the per-release manifest of release @p tag
/// ("v1.2.0"), checked by a client on @p channel: by the keys verify_channel_manifest() takes
/// for @p channel, and with a trusted comment that is exactly
/// `file:release-manifest.json tag:<tag> channels:<list>`, where list is the comma-separated
/// channels the release was published to and names @p channel. A manifest signed for another
/// release is refused as WrongRelease, one whose channels leave @p channel out as WrongChannel.
Verdict verify_release_manifest(std::string_view message, const Signatures& sigs,
                                std::string_view tag, std::string_view channel,
                                const ChannelKeys& keys);

/// A short English description of @p v for logs and error text.
const char* describe(Verdict v);

} // namespace helix::release_signature
