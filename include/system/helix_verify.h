// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// The command line of helix-verify, the small static binary install.sh runs to check a
/// channel manifest's signature on printers that have no minisign
/// (docs/devel/RELEASE_SIGNING.md § "install.sh").
///
///   helix-verify manifest <channel> <manifest.json> <manifest.json.minisig> [--key <base64>]
///
/// The check is release_signature::verify_channel_manifest() against the keys compiled into
/// this build; `--key` replaces both of them, as `release_pubkey` in update_urls.json does for
/// the app. Writes one line: "verified" on stdout, or the refusal reason on stderr.
namespace helix::verify_cli {

/// Exit status: the signature verified.
inline constexpr int kExitVerified = 0;
/// Exit status: a signature is present and does not verify (bad, wrong key, wrong channel,
/// legacy, malformed). The installer refuses the release.
inline constexpr int kExitRefused = 1;
/// Exit status: bad arguments or a file that cannot be read. Nothing was judged.
inline constexpr int kExitUsage = 2;

/// Runs helix-verify with @p argv (argv[0] is the program name) and returns its exit status.
int helix_verify_main(int argc, const char* const* argv);

} // namespace helix::verify_cli
