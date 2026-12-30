// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "board_identity.h"
#include "helix_version.h"
#include "json_utils.h"
#include "lvgl.h"
#include "platform_table.h"
#include "spdlog/spdlog.h"
#include "system/release_signature.h"
#include "system/update_checker.h"
#include "update_checker_internal.h"
#include "version.h"

#include <cctype>
#include <cstdio>

#include "hv/json.hpp"

using namespace helix;
using namespace helix::update_checker_detail;

using json = nlohmann::json;

namespace {

/// Where a GitHub release's assets download from: `<prefix><tag>/<file>`.
constexpr const char* kGithubDownloadPrefix =
    "https://github.com/prestonbrown/helixscreen/releases/download/";

/// The largest body each update-check fetch reads. A response that declares or sends more is
/// refused as a failed fetch, so a hostile or broken server never has the device buffer it.
/// A channel or per-release manifest and its signature: the limits helix-verify holds a
/// channel manifest and install.sh a signature to.
constexpr size_t kMaxReleaseManifestBytes = 4u << 20;
constexpr size_t kMaxReleaseSignatureBytes = 1024;
// A .pqsig is two signatures in base64, about 28 KB.
constexpr size_t kMaxPqSignatureBytes = 64 * 1024;

std::string json_string_or_empty(const json& j, const std::string& key) {
    return helix::json_util::safe_string(j, key.c_str());
}

} // namespace

namespace helix::update_checker_detail {

/// "'mips' or 'k1'": the keys a lookup tried, for logs and errors.
std::string describe_asset_keys(const std::vector<std::string>& asset_keys) {
    std::string out;
    for (const auto& key : asset_keys) {
        out += (out.empty() ? "'" : " or '") + key + "'";
    }
    return out;
}

/// This build's release_asset_keys(), on the board it is running on.
std::vector<std::string> this_build_release_asset_keys() {
    return helix::platform::release_asset_keys(helix::platform::current_key(),
                                               helix::board::current());
}

/// What this build runs on, for the "no build for the ..." refusal. A generic host has no
/// board name, so its platform's name stands in ("Raspberry Pi").
std::string this_board_display_name() {
    const std::string name = helix::board::current_info().display_name;
    return name.empty() ? helix::platform::display_name(helix::platform::current_key()) : name;
}

} // namespace helix::update_checker_detail

namespace {

/// Picks @p platform_key's asset out of a GitHub release asset list into
/// @p info. False, leaving @p info untouched, when the release has none.
/// The zip wins; the versioned tar.gz serves a release that predates the
/// zip-only ones and has no zip.
bool select_github_asset(const json& assets, const std::string& platform_key,
                         UpdateChecker::ReleaseInfo& info) {
    const std::string zip_name = "helixscreen-" + platform_key + ".zip";
    const std::string platform_prefix = "helixscreen-" + platform_key + "-";
    spdlog::info("[UpdateChecker] Platform key: '{}', prefer '{}' else prefix '{}...tar.gz'",
                 platform_key, zip_name, platform_prefix);

    std::string tar_name;
    std::string tar_url;
    size_t tar_size = 0;
    for (const auto& asset : assets) {
        const std::string name = json_util::safe_string(asset, "name");
        if (name == zip_name) {
            info.download_url = json_util::safe_string(asset, "browser_download_url");
            info.download_bytes = json_util::safe_size_t(asset, "size");
            spdlog::info("[UpdateChecker] Selected asset: {} ({} bytes)", name,
                         info.download_bytes);
            return true;
        }
        // The version's 'v' must sit directly after the platform prefix:
        // a longer platform key that extends this one (x86-desktop for x86)
        // carries the prefix too and must not be selected for the shorter
        // key. Asset names are helixscreen-<plat>-v<version>.tar.gz.
        const size_t after_prefix = platform_prefix.size();
        if (tar_url.empty() && name.size() > after_prefix + 1 && name[after_prefix] == 'v' &&
            isdigit(static_cast<unsigned char>(name[after_prefix + 1])) &&
            name.compare(0, after_prefix, platform_prefix) == 0 &&
            name.find(".tar.gz") != std::string::npos) {
            tar_name = name;
            tar_url = json_util::safe_string(asset, "browser_download_url");
            tar_size = json_util::safe_size_t(asset, "size");
        }
    }
    if (tar_url.empty()) {
        return false;
    }
    info.download_url = tar_url;
    info.download_bytes = tar_size;
    spdlog::info("[UpdateChecker] Selected tar.gz asset (no zip present): {} ({} bytes)", tar_name,
                 info.download_bytes);
    return true;
}

bool parse_github_release(const json& j, UpdateChecker::ReleaseInfo& info, std::string& error,
                          const std::vector<std::string>& asset_keys) {
    info.tag_name = json_string_or_empty(j, "tag_name");
    info.release_notes = json_string_or_empty(j, "body");
    info.published_at = json_string_or_empty(j, "published_at");
    info.version = strip_version_prefix(info.tag_name);

    if (info.version.empty()) {
        error = "Invalid release format: missing tag_name";
        return false;
    }

    if (!helix::version::parse_version(info.version).has_value()) {
        error = "Invalid version format: " + info.tag_name;
        return false;
    }

    // Find the platform-specific binary asset: the unversioned zip
    // ("helixscreen-<plat>.zip"), or the versioned tar.gz
    // ("helixscreen-<plat>-v1.2.3.tar.gz") of a release that has no zip.
    if (const json* assets = helix::json_util::find_array(j, "assets")) {
        bool found = false;
        for (const auto& key : asset_keys) {
            if (select_github_asset(*assets, key, info)) {
                found = true;
                break;
            }
        }
        // No fallback to arbitrary assets — wrong-platform binaries can brick devices
        if (!found && !asset_keys.empty()) {
            spdlog::warn("[UpdateChecker] No asset found for platform {} in release {}",
                         describe_asset_keys(asset_keys), info.version);
        }
    }

    return true;
}

/// Populate ReleaseInfo download URLs from a per-platform manifest asset
/// object (R2 + dev manifest schema). Prefers `zip_url`/`zip_sha256`, falls
/// back to `url`/`sha256` (the tar.gz of a release from before the zip-only
/// manifests) only when no zip is in the manifest.
void populate_release_urls_from_manifest(const json& platform_asset,
                                         UpdateChecker::ReleaseInfo& info) {
    std::string zip_url = json_string_or_empty(platform_asset, "zip_url");
    if (!zip_url.empty()) {
        info.download_url = zip_url;
        info.sha256 = json_string_or_empty(platform_asset, "zip_sha256");
        // A manifest from before zip_size existed carries only the tar.gz size.
        info.download_bytes = json_util::safe_uint64(
            platform_asset, "zip_size", json_util::safe_uint64(platform_asset, "size"));
    } else {
        info.download_url = json_string_or_empty(platform_asset, "url");
        info.sha256 = json_string_or_empty(platform_asset, "sha256");
        info.download_bytes = json_util::safe_uint64(platform_asset, "size");
    }
}

} // namespace

// Outside the anonymous namespace: declared in the header and exercised
// directly by tests/unit/test_update_checker.cpp.
namespace helix {
std::string strip_version_prefix(const std::string& tag) {
    if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) {
        return tag.substr(1);
    }
    return tag;
}

bool parse_github_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                          std::string& error) {
    return parse_github_release(json_str, info, error, this_build_release_asset_keys());
}

bool parse_github_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                          std::string& error, const std::vector<std::string>& asset_keys) {
    try {
        auto j = json::parse(json_str);
        // :: reaches the anonymous-namespace json overload; unqualified lookup
        // stops at this namespace and selects the string overloads above.
        return ::parse_github_release(j, info, error, asset_keys);
    } catch (const json::exception& e) {
        error = std::string("JSON parse error: ") + e.what();
        return false;
    } catch (const std::exception& e) {
        error = std::string("Parse error: ") + e.what();
        return false;
    }
}

bool is_beta_line_version(const std::string& version) {
    const auto v = version::parse_version(version);
    if (!v)
        return false;
    const std::string first = v->prerelease.substr(0, v->prerelease.find('.'));
    return first.empty() || first == "beta" || first == "rc";
}

namespace {

/// The non-draft release in GitHub's list @p json_str with the highest version @p wanted
/// accepts, wherever it sits: the list's order is not precedence.
bool parse_newest_github_release(const std::string& json_str, bool (*wanted)(const std::string&),
                                 UpdateChecker::ReleaseInfo& info, std::string& error,
                                 const std::vector<std::string>& asset_keys) {
    const auto releases = json::parse(json_str, nullptr, false);
    if (releases.is_discarded() || !releases.is_array() || releases.empty()) {
        error = "Empty or invalid releases array";
        return false;
    }
    std::optional<version::Version> best;
    for (const auto& rel : releases) {
        if (!rel.is_object() || json_util::safe_bool(rel, "draft"))
            continue;
        UpdateChecker::ReleaseInfo candidate;
        std::string candidate_error;
        if (!::parse_github_release(rel, candidate, candidate_error, asset_keys) ||
            !wanted(candidate.version))
            continue;
        const auto v = version::parse_version(candidate.version);
        if (!best || *v > *best) {
            best = v;
            info = std::move(candidate);
        }
    }
    if (best)
        return true;
    error = "No valid releases found";
    return false;
}

bool is_prerelease_version(const std::string& version) {
    const auto v = version::parse_version(version);
    return v && !v->prerelease.empty();
}

} // namespace

bool parse_github_beta_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                               std::string& error, const std::vector<std::string>& asset_keys) {
    // GitHub marks the devel line's alphas as prereleases too; Beta never offers one.
    return parse_newest_github_release(json_str, &is_beta_line_version, info, error, asset_keys);
}

bool parse_github_dev_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                              std::string& error, const std::vector<std::string>& asset_keys) {
    return parse_newest_github_release(json_str, &is_prerelease_version, info, error, asset_keys);
}

bool release_has_build_for(const UpdateChecker::ReleaseInfo& info,
                           const std::vector<std::string>& asset_keys) {
    return asset_keys.empty() || !info.download_url.empty();
}

bool release_has_build_for_this_board(const UpdateChecker::ReleaseInfo& info) {
    return release_has_build_for(info, this_build_release_asset_keys());
}

std::string no_build_message(const std::string& version, const std::string& board_name) {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  lv_tr("v%s has no build for the %s, so it can't be installed here. Pick a "
                        "channel with a newer release."),
                  version.c_str(), board_name.c_str());
    return buf;
}

std::string unverified_release_message(const std::string& version) {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  lv_tr("Couldn't reach the release server, so v%s can't be verified or "
                        "installed here."),
                  version.c_str());
    return buf;
}

CheckRefusal check_refusal(const UpdateChecker::ReleaseInfo& info,
                           const std::vector<std::string>& asset_keys) {
    if (!release_has_build_for(info, asset_keys))
        return CheckRefusal::NoBuild;
    // start_download() refuses what release_is_verified() refuses, so it is never offered:
    // a GitHub-fallback release whose own signed manifest did not verify can name a version,
    // never make it installable. A build with no
    // asset keys installs outside the release assets and has no hash to check, so for it
    // the signature alone decides.
    const bool verified = asset_keys.empty() ? info.signature_verified : release_is_verified(info);
    if (!verified)
        return CheckRefusal::Unverified;
    return CheckRefusal::None;
}

CheckOutcome decide_check_outcome(const std::string& installed,
                                  const UpdateChecker::ReleaseInfo& info) {
    return decide_check_outcome(installed, info, this_build_release_asset_keys());
}

CheckOutcome decide_check_outcome(const std::string& installed,
                                  const UpdateChecker::ReleaseInfo& info,
                                  const std::vector<std::string>& asset_keys) {
    CheckOutcome out;
    switch (compare_channel_version(installed, info.version)) {
    case ChannelVersionRelation::Older:
        out.is_downgrade = true;
        [[fallthrough]];
    case ChannelVersionRelation::Newer:
        // A release this board cannot install is refused up front, rather than as
        // an Install button that fails.
        out.refusal = check_refusal(info, asset_keys);
        if (out.refusal == CheckRefusal::None) {
            out.status = UpdateChecker::Status::UpdateAvailable;
        } else {
            out.status = UpdateChecker::Status::Error;
            out.is_downgrade = false;
        }
        break;
    case ChannelVersionRelation::Same:
    case ChannelVersionRelation::Unknown:
    default:
        out.status = UpdateChecker::Status::UpToDate;
        break;
    }
    return out;
}

ChannelRead pick_channel_release(const std::string& installed,
                                 const std::vector<ChannelRead>& reads) {
    const ChannelRead* best = nullptr;
    std::optional<version::Version> best_version;
    const ChannelRead* first_failure = nullptr;
    for (const auto& read : reads) {
        if (!read.ok) {
            if (!first_failure)
                first_failure = &read;
            continue;
        }
        const auto v = version::parse_version(read.info.version);
        // On a tie, a release read from a signed manifest beats one GitHub only announces.
        const bool tie_won_by_manifest = best && v && best_version && *v == *best_version &&
                                         read.info.signature_verified &&
                                         !best->info.signature_verified;
        if (!best || (v && (!best_version || *v > *best_version)) || tie_won_by_manifest) {
            best = &read;
            best_version = v;
        }
    }
    if (!first_failure)
        return best ? *best : ChannelRead{};
    if (best &&
        compare_channel_version(installed, best->info.version) == ChannelVersionRelation::Newer)
        return *best;
    return *first_failure;
}

bool parse_release_manifest(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                            std::string& error, const std::vector<std::string>& asset_keys) {
    try {
        auto j = json::parse(json_str);

        info.version = json_string_or_empty(j, "version");
        if (info.version.empty()) {
            error = "Missing 'version' field in manifest";
            return false;
        }

        info.tag_name = json_string_or_empty(j, "tag");
        info.release_notes = json_string_or_empty(j, "notes");
        info.published_at = json_string_or_empty(j, "published_at");

        const json* assets = helix::json_util::find_object(j, "assets");
        if (!assets || assets->empty()) {
            error = "Missing or empty 'assets' in manifest";
            return false;
        }

        for (const auto& key : asset_keys) {
            if (const json* asset = helix::json_util::find_member(*assets, key.c_str())) {
                spdlog::debug("[UpdateChecker] Manifest asset key: '{}'", key);
                populate_release_urls_from_manifest(*asset, info);
                return true;
            }
        }
        // Same as parse_github_release(): the version is real, the download stays
        // empty, and the caller decides what a release with no build means.
        if (asset_keys.empty()) {
            return true;
        }
        spdlog::warn("[UpdateChecker] No asset found for platform {} in manifest {}",
                     describe_asset_keys(asset_keys), info.version);
        return true;

    } catch (const json::exception& e) {
        error = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

namespace {

// Whether both signature files of @p what ("manifest", "release manifest") were fetched; when
// not, @p error says which is missing.
bool signatures_fetched(const FetchedSignatures& sigs, const std::string& what,
                        std::string& error) {
    for (const auto& [status, name] : {std::pair{sigs.minisig_status, "signature"},
                                       std::pair{sigs.pqsig_status, "post-quantum signature"}}) {
        if (status == 200)
            continue;
        error = status == 0
                    ? "could not fetch the " + what + " " + name
                    : what + " is not signed (" + name + " HTTP " + std::to_string(status) + ")";
        return false;
    }
    return true;
}

} // namespace

bool parse_signed_release_manifest(const std::string& json_str, const FetchedSignatures& sigs,
                                   std::string_view channel,
                                   const release_signature::ChannelKeys& keys,
                                   UpdateChecker::ReleaseInfo& info, std::string& error,
                                   const std::vector<std::string>& asset_keys) {
    if (!signatures_fetched(sigs, "manifest", error))
        return false;
    const auto verdict = release_signature::verify_channel_manifest(
        json_str, {sigs.minisig, sigs.pqsig}, channel, keys);
    if (verdict != release_signature::Verdict::Ok) {
        error = std::string("manifest signature refused: ") + release_signature::describe(verdict);
        return false;
    }
    UpdateChecker::ReleaseInfo parsed;
    if (!parse_release_manifest(json_str, parsed, error, asset_keys)) {
        return false;
    }
    parsed.signature_verified = true;
    info = std::move(parsed);
    return true;
}

bool release_is_verified(const UpdateChecker::ReleaseInfo& info) {
    return info.signature_verified && !info.sha256.empty();
}

std::string github_release_asset_url(const std::string& tag, std::string_view file) {
    // The tag lands in a URL path, so it is held to what a release tag is made of.
    if (tag.size() < 2 || tag[0] != 'v' || !version::parse_version(tag.substr(1)))
        return "";
    for (const char c : tag) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-')
            return "";
    }
    return std::string(kGithubDownloadPrefix) + tag + "/" + std::string(file);
}

std::string release_mirror_url(const std::string& download_url, const std::string& r2_base,
                               const std::string& tag) {
    if (r2_base.empty() || tag.empty())
        return "";
    const std::string dir = r2_base + "/releases/" + tag + "/";
    if (download_url.size() <= dir.size() || download_url.compare(0, dir.size(), dir) != 0)
        return "";
    const std::string file = download_url.substr(dir.size());
    if (file[0] == '.')
        return "";
    for (const char c : file) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_')
            return "";
    }
    return github_release_asset_url(tag, file);
}

size_t download_first_available(const std::vector<std::string>& urls,
                                const std::function<size_t(const std::string&)>& download,
                                const std::function<bool()>& stop, std::string* used) {
    for (const auto& url : urls) {
        if (url.empty())
            continue;
        if (stop())
            return 0;
        const size_t got = download(url);
        if (got != 0) {
            if (used)
                *used = url;
            return got;
        }
    }
    return 0;
}

bool parse_signed_github_release_manifest(const std::string& json_str,
                                          const FetchedSignatures& sigs, const std::string& tag,
                                          std::string_view channel,
                                          const release_signature::ChannelKeys& keys,
                                          UpdateChecker::ReleaseInfo& info, std::string& error,
                                          const std::vector<std::string>& asset_keys) {
    if (!signatures_fetched(sigs, "release manifest", error))
        return false;
    if (json_str.size() > kMaxReleaseManifestBytes ||
        sigs.minisig.size() > kMaxReleaseSignatureBytes ||
        sigs.pqsig.size() > kMaxPqSignatureBytes) {
        error = "release manifest or signature is too large";
        return false;
    }
    const auto verdict = release_signature::verify_release_manifest(
        json_str, {sigs.minisig, sigs.pqsig}, tag, channel, keys);
    if (verdict != release_signature::Verdict::Ok) {
        error = std::string("release manifest signature refused: ") +
                release_signature::describe(verdict);
        return false;
    }
    UpdateChecker::ReleaseInfo parsed;
    if (!parse_release_manifest(json_str, parsed, error, asset_keys))
        return false;
    // The signature names the tag; the manifest it covers must describe that same release.
    if (parsed.tag_name != tag || parsed.version != strip_version_prefix(tag)) {
        error = "release manifest describes " + parsed.tag_name + ", not " + tag;
        return false;
    }
    parsed.signature_verified = true;
    info = std::move(parsed);
    return true;
}

namespace update_checker_detail {

/// Fetches @p manifest_url and, only when that answers 200, its `.minisig` and `.pqsig`, each
/// within its size limit.
SignedManifestFetch fetch_signed_manifest(const std::string& manifest_url, const HttpGet& get) {
    SignedManifestFetch out;
    out.manifest = get(manifest_url, kMaxReleaseManifestBytes);
    if (out.manifest.status != 200)
        return out;
    auto minisig = get(manifest_url + ".minisig", kMaxReleaseSignatureBytes);
    out.sigs.minisig_status = minisig.status;
    out.sigs.minisig = std::move(minisig.body);
    auto pqsig = get(manifest_url + std::string(release_signature::kPqSignatureSuffix),
                     kMaxPqSignatureBytes);
    out.sigs.pqsig_status = pqsig.status;
    out.sigs.pqsig = std::move(pqsig.body);
    return out;
}

} // namespace update_checker_detail

UpdateChecker::ReleaseInfo
verify_github_fallback_release(const UpdateChecker::ReleaseInfo& api_release,
                               const std::string& installed, std::string_view channel,
                               const HttpGet& get, const release_signature::ChannelKeys& keys,
                               const std::vector<std::string>& asset_keys) {
    // Every release keeps its signed manifest, so a source steering the fallback could pick
    // any past one; only a forward move is vouched for.
    if (compare_channel_version(installed, api_release.version) != ChannelVersionRelation::Newer)
        return api_release;
    const std::string manifest_url =
        github_release_asset_url(api_release.tag_name, release_signature::kReleaseManifestFile);
    if (manifest_url.empty()) {
        spdlog::warn("[UpdateChecker] GitHub tag '{}' is not a release tag", api_release.tag_name);
        return api_release;
    }
    const auto fetched = fetch_signed_manifest(manifest_url, get);
    if (fetched.manifest.too_large) {
        spdlog::warn("[UpdateChecker] {} {} is too large", api_release.tag_name,
                     release_signature::kReleaseManifestFile);
        return api_release;
    }
    if (fetched.manifest.status != 200) {
        spdlog::warn("[UpdateChecker] {} has no {} (HTTP {})", api_release.tag_name,
                     release_signature::kReleaseManifestFile, fetched.manifest.status);
        return api_release;
    }
    UpdateChecker::ReleaseInfo verified;
    std::string error;
    if (!parse_signed_github_release_manifest(fetched.manifest.body, fetched.sigs,
                                              api_release.tag_name, channel, keys, verified, error,
                                              asset_keys)) {
        spdlog::error("[UpdateChecker] {} refused: {}", manifest_url, error);
        return api_release;
    }
    spdlog::debug("[UpdateChecker] {} signature verified for {}", manifest_url, channel);
    return verified;
}
} // namespace helix

// Channel Version Comparison

// Deliberately at global scope rather than in the anonymous namespace above:
// it is declared in the header and exercised directly by
// tests/unit/test_update_checker.cpp.
ChannelVersionRelation compare_channel_version(const std::string& installed,
                                               const std::string& channel_version) {
    auto current = helix::version::parse_version(installed);
    auto served = helix::version::parse_version(channel_version);

    if (!current || !served) {
        return ChannelVersionRelation::Unknown;
    }
    if (*served == *current) {
        return ChannelVersionRelation::Same;
    }
    return *served > *current ? ChannelVersionRelation::Newer : ChannelVersionRelation::Older;
}
