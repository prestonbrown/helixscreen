// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string_view>

/// Checks minisign signatures on release manifests (docs/devel/RELEASE_SIGNING.md).
///
/// Only prehashed signatures (`minisign -S -H`, algorithm "ED": Ed25519 over the BLAKE2b-512
/// of the file) are accepted; a legacy signature over the raw file is refused, as the release
/// workflow and the easy installer refuse it. The trusted comment's global signature is checked
/// too, so a comment cannot be swapped onto someone else's signature.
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

/// The keys a channel manifest may be signed with: @c release on every channel, @c dev on the
/// dev channel only. An empty @c dev trusts no second key.
struct ChannelKeys {
    std::string_view release;
    std::string_view dev;
};

/// The keys this build trusts.
inline constexpr ChannelKeys kTrustedKeys{kReleasePublicKey, kDevPublicKey};

/// The channel whose manifest is signed with the dev key as well as the release key.
inline constexpr std::string_view kDevChannel = "dev";

enum class Verdict {
    Ok,
    MalformedKey,       ///< the public key is not a minisign Ed25519 key
    MalformedDevKey,    ///< verify_channel_manifest(): the dev key is not a minisign Ed25519 key
    MalformedSignature, ///< not the four-line .minisig layout, or bad base64 or lengths
    LegacySignature,    ///< signed without -H; refused
    WrongKey,           ///< signed by a key other than the one given
    BadSignature,       ///< the message or the trusted comment does not match the signature
    WrongChannel,       ///< the trusted comment does not name the channel checking it
    WrongRelease,       ///< verify_release_manifest(): signed for another tag, or not a
                        ///< per-release manifest
};

/// Whether @p minisig (the text of a .minisig file) is a valid prehashed signature over
/// @p message by @p public_key (the base64 key line of a minisign .pub file, or the whole
/// file's text).
Verdict verify(std::string_view message, std::string_view minisig, std::string_view public_key);

/// Whether @p minisig is a valid signature over the manifest of @p channel ("stable", "beta",
/// "dev"): by keys.release on any channel, or by keys.dev on the dev channel only, and with a
/// trusted comment that is exactly `file:manifest.json channel:<channel>`, so a manifest signed
/// for one channel is refused on another.
Verdict verify_channel_manifest(std::string_view message, std::string_view minisig,
                                std::string_view channel, const ChannelKeys& keys);

/// The name of the per-release manifest attached to each GitHub release beside its zips,
/// with its signature as `<name>.minisig`.
inline constexpr std::string_view kReleaseManifestFile = "release-manifest.json";

/// Whether @p minisig is a valid signature over the per-release manifest of release @p tag
/// ("v1.2.0"), checked by a client on @p channel: by the keys verify_channel_manifest() takes
/// for @p channel, and with a trusted comment that is exactly
/// `file:release-manifest.json tag:<tag> channels:<list>`, where list is the comma-separated
/// channels the release was published to and names @p channel. A manifest signed for another
/// release is refused as WrongRelease, one whose channels leave @p channel out as WrongChannel.
Verdict verify_release_manifest(std::string_view message, std::string_view minisig,
                                std::string_view tag, std::string_view channel,
                                const ChannelKeys& keys);

/// A short English description of @p v for logs and error text.
const char* describe(Verdict v);

} // namespace helix::release_signature
