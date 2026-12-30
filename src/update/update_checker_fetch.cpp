// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "helix_version.h"
#include "hv/requests.h"
#include "spdlog/spdlog.h"
#include "system/release_signature.h"
#include "system/tls_trust.h"
#include "system/update_checker.h"
#include "update_checker_internal.h"

#ifdef __ANDROID__
#include "system/android_update_source.h"
#endif
#include "platform_build.h"
#ifdef HELIX_SANDBOXED_APP_BUILD
#include "system/platform_https.h"
#endif

#include <atomic>
#include <chrono>
#include <memory>

using namespace helix;
using namespace helix::update_checker_detail;

namespace {

constexpr const char* kGithubApiUrl =
    "https://api.github.com/repos/prestonbrown/helixscreen/releases/latest";

/// GitHub API URL for all releases (beta channel uses this)
constexpr const char* kGithubReleasesUrl =
    "https://api.github.com/repos/prestonbrown/helixscreen/releases";

/// GitHub's releases/latest answer: one release, about 70 KB.
constexpr size_t kMaxGithubReleaseBytes = 1u << 20;
/// GitHub's releases list: a page of 30 releases with their notes, about 2.6 MB.
constexpr size_t kMaxGithubReleaseListBytes = 8u << 20;

constexpr int kHttpTimeoutSeconds = 30;

/// Perform an HTTP GET using the best available stack.
///
/// On Android, libhv is compiled without SSL (no NDK OpenSSL) so we route
/// through Android's Java HttpURLConnection via JNI. Everywhere else we use
/// helix::tls::trusted_request(), which verifies our servers' certificates.
///
/// A status of 0 means transport failure (DNS, connection, TLS, JNI) or a body over
/// @p max_bytes, which also sets too_large. The body is then empty everywhere but
/// Android, where a transport failure carries a short error message.
static helix::HttpGetResult do_http_get(const std::string& url, size_t max_bytes,
                                        const std::string& accept = "") {
    const std::string ua = HELIX_USER_AGENT;

#ifdef HELIX_SANDBOXED_APP_BUILD
    auto [status, body] =
        helix::platform_https::https_get(url, ua, accept, kHttpTimeoutSeconds, max_bytes);
    if (status == helix::platform_https::kBodyTooLarge)
        return {0, "", true};
    return {status, std::move(body)};
#else
    auto req = std::make_shared<HttpRequest>();
    req->method = HTTP_GET;
    req->url = url;
    req->timeout = kHttpTimeoutSeconds;
    req->headers["User-Agent"] = ua;
    if (!accept.empty()) {
        req->headers["Accept"] = accept;
    }
    helix::tls::TransferFailure failure;
    auto resp = helix::tls::trusted_request(req, &failure, max_bytes);
    if (!resp) {
        return {0, "", failure.kind == helix::tls::FailureKind::TooLarge};
    }
    return {resp->status_code, std::move(resp->body)};
#endif
}

/// do_http_get() as a helix::HttpGet that fails at once after @p cancelled is set.
helix::HttpGet cancellable_http_get(const std::atomic<bool>& cancelled) {
    return [&cancelled](const std::string& url, size_t max_bytes) -> helix::HttpGetResult {
        if (cancelled)
            return {};
        spdlog::debug("[UpdateChecker] Requesting: {}", url);
        return do_http_get(url, max_bytes);
    };
}

/// Why a GitHub API answer cannot be read, or empty for a 200.
std::string github_answer_error(const helix::HttpGetResult& got) {
    if (got.too_large)
        return "GitHub response too large";
    if (got.status == 0)
        return "Connection failed (R2 + GitHub)";
    if (got.status != 200)
        return "HTTP " + std::to_string(got.status);
    return "";
}

} // namespace

// Worker Thread

void UpdateChecker::do_check() {
    spdlog::debug("[UpdateChecker] Worker thread started");
    // Manifest, signature, and GitHub fallback share one CA store load.
    const helix::tls::TrustSession trust;

    try {
        // Record check time at start (under mutex for thread safety)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_check_time_ = std::chrono::steady_clock::now();
        }

        if (cancelled_) {
            spdlog::debug("[UpdateChecker] Check cancelled before network request");
            return;
        }

        // Use channel cached on main thread (Config is NOT thread-safe)
        auto channel = cached_channel_;
        const char* channel_name = (channel == UpdateChannel::Beta)  ? "Beta"
                                   : (channel == UpdateChannel::Dev) ? "Dev"
                                                                     : "Stable";
        spdlog::info("[UpdateChecker] Checking {} channel", channel_name);

        ReleaseInfo info;
        std::string error;
        bool ok = false;

        switch (channel) {
        case UpdateChannel::Beta:
            ok = fetch_beta_release(info, error);
            break;
        case UpdateChannel::Dev:
            ok = fetch_dev_release(info, error);
            break;
        case UpdateChannel::Stable:
        default:
            ok = fetch_stable_release(info, error);
            break;
        }

        if (cancelled_) {
            spdlog::debug("[UpdateChecker] Check cancelled after network request");
            return;
        }

#ifdef __ANDROID__
        if (report_play_verdict(ok ? info : ReleaseInfo{}, ok ? "" : error)) {
            return;
        }
#endif

        if (!ok) {
            spdlog::warn("[UpdateChecker] {}", error);
            report_result(Status::Error, std::nullopt, error);
            return;
        }

        std::string current_version = HELIX_VERSION;
        spdlog::debug("[UpdateChecker] Current: {}, Latest: {}", current_version, info.version);

        report_fetched_release(std::move(info), current_version);

        spdlog::debug("[UpdateChecker] Worker thread finished");
    } catch (const std::exception& e) {
        spdlog::error("[UpdateChecker] Exception in worker thread: {}", e.what());
        report_result(Status::Error, std::nullopt, std::string("Internal error: ") + e.what());
    } catch (...) {
        spdlog::error("[UpdateChecker] Unknown exception in worker thread");
        report_result(Status::Error, std::nullopt, "Internal error (unknown exception)");
    }
}

#ifdef __ANDROID__
bool UpdateChecker::report_play_verdict(ReleaseInfo manifest, const std::string& manifest_error) {
    namespace android = helix::android;
    const std::string installer = android::installer_package();
    android::PlayUpdateQuery play;
    if (android::installed_by_play(installer)) {
        play = android::query_play_update(kHttpTimeoutSeconds);
    }
    const auto verdict = android::decide_update(installer, play, manifest.version);
    if (verdict.kind == android::UpdateVerdict::Kind::Manifest) {
        return false;
    }
    if (cancelled_) {
        spdlog::debug("[UpdateChecker] Check cancelled during Play query");
        return true;
    }
    if (!manifest_error.empty()) {
        spdlog::info("[UpdateChecker] Manifest unavailable, Google Play decides: {}",
                     manifest_error);
    }

    if (verdict.kind == android::UpdateVerdict::Kind::None) {
        spdlog::info("[UpdateChecker] No update announced for this Play install: {}",
                     verdict.reason);
        report_result(Status::UpToDate, std::nullopt, "");
        return true;
    }

    ReleaseInfo info;
    if (verdict.manifest_describes_it) {
        info = std::move(manifest);
    } else {
        info.version = verdict.version;
        info.tag_name = "v" + verdict.version;
    }
    info.is_downgrade = false;
    spdlog::info("[UpdateChecker] Google Play offers {} -> {}", HELIX_VERSION, info.version);
    report_result(Status::UpdateAvailable, info, "");
    return true;
}
#endif

std::string UpdateChecker::get_r2_base_url() const {
    return cached_r2_base_url_;
}

UpdateChecker::ManifestFetch UpdateChecker::fetch_r2_manifest(const std::string& channel,
                                                              ReleaseInfo& info,
                                                              std::string& error) {
    std::string base = get_r2_base_url();
    if (base.empty()) {
        error = "R2 base URL not configured";
        return ManifestFetch::Unreachable;
    }
    const auto result =
        fetch_verified_manifest(base + "/" + channel + "/manifest.json", channel, info, error);
    if (result == ManifestFetch::Ok) {
        spdlog::debug("[UpdateChecker] R2 manifest parsed: {} ({})", info.version, channel);
    } else {
        error = "R2 " + error;
    }
    return result;
}

UpdateChecker::ManifestFetch UpdateChecker::fetch_verified_manifest(const std::string& manifest_url,
                                                                    const std::string& channel,
                                                                    ReleaseInfo& info,
                                                                    std::string& error) {
    const auto fetched =
        helix::fetch_signed_manifest(manifest_url, cancellable_http_get(cancelled_));

    if (cancelled_)
        return ManifestFetch::Unreachable;

    if (fetched.manifest.too_large) {
        error = "Manifest too large (" + manifest_url + ")";
        return ManifestFetch::Unreachable;
    }

    if (fetched.manifest.status == 0) {
        error = "Connection failed (" + manifest_url + ")";
        return ManifestFetch::Unreachable;
    }

    if (fetched.manifest.status != 200) {
        error = "HTTP " + std::to_string(fetched.manifest.status) + " (" + manifest_url + ")";
        return ManifestFetch::Unreachable;
    }

    const helix::release_signature::ChannelKeys keys{cached_release_pubkey_, cached_dev_pubkey_,
                                                     cached_release_pq_pubkeys_,
                                                     cached_dev_pq_pubkeys_};
    if (!helix::parse_signed_release_manifest(fetched.manifest.body, fetched.sigs, channel, keys,
                                              info, error, this_build_release_asset_keys())) {
        spdlog::error("[UpdateChecker] {} refused: {}", manifest_url, error);
        return ManifestFetch::Refused;
    }
    spdlog::debug("[UpdateChecker] {} signature verified", manifest_url);
    return ManifestFetch::Ok;
}

// Channel-specific fetch methods
bool UpdateChecker::fetch_stable_release(ReleaseInfo& info, std::string& error) {
    // Try R2 CDN first (manifest has version/assets, but notes may be sparse)
    const auto r2 = fetch_r2_manifest("stable", info, error);
    if (r2 == ManifestFetch::Refused) {
        return false;
    }
    if (r2 == ManifestFetch::Ok) {
        return true;
    }
    std::string r2_error = error;
    spdlog::debug("[UpdateChecker] R2 stable fetch failed ({}), falling back to GitHub", r2_error);
    error.clear();

    spdlog::debug("[UpdateChecker] Requesting: {}", kGithubApiUrl);
    const auto got =
        do_http_get(kGithubApiUrl, kMaxGithubReleaseBytes, "application/vnd.github.v3+json");

    if (cancelled_)
        return false;

    error = github_answer_error(got);
    if (!error.empty())
        return false;

    if (!helix::parse_github_release(got.body, info, error))
        return false;
    verify_github_release(info, "stable");
    return true;
}

bool UpdateChecker::fetch_beta_release(ReleaseInfo& info, std::string& error) {
    // A graduated stable release outranks every beta of its line, and the beta manifest
    // names it only once the release workflow has published it there, so Beta reads both
    // and offers the newer: Beta never trails Stable.
    std::vector<helix::ChannelRead> reads(2);
    reads[0].ok = fetch_beta_line_release(reads[0].info, reads[0].error);
    if (cancelled_)
        return false;
    reads[1].ok = fetch_stable_release(reads[1].info, reads[1].error);
    if (cancelled_)
        return false;
    if (!reads[0].ok)
        spdlog::warn("[UpdateChecker] Beta: beta release unavailable ({})", reads[0].error);
    if (!reads[1].ok)
        spdlog::warn("[UpdateChecker] Beta: stable release unavailable ({})", reads[1].error);

    auto picked = helix::pick_channel_release(HELIX_VERSION, reads);
    if (!picked.ok) {
        error = picked.error;
        return false;
    }
    spdlog::info("[UpdateChecker] Beta: beta serves {}, stable serves {}; offering {}",
                 reads[0].ok ? reads[0].info.version : "nothing",
                 reads[1].ok ? reads[1].info.version : "nothing", picked.info.version);
    info = std::move(picked.info);
    return true;
}

bool UpdateChecker::fetch_beta_line_release(ReleaseInfo& info, std::string& error) {
    // Try R2 CDN first (manifest has version/assets, but notes may be sparse)
    const auto r2 = fetch_r2_manifest("beta", info, error);
    if (r2 == ManifestFetch::Refused) {
        return false;
    }
    if (r2 == ManifestFetch::Ok) {
        return true;
    }
    spdlog::debug("[UpdateChecker] R2 beta fetch failed ({}), falling back to GitHub", error);
    return fetch_github_list_release("beta", &helix::parse_github_beta_release, info, error);
}

bool UpdateChecker::fetch_github_list_release(std::string_view channel,
                                              bool (*parse)(const std::string&, ReleaseInfo&,
                                                            std::string&,
                                                            const std::vector<std::string>&),
                                              ReleaseInfo& info, std::string& error) {
    error.clear();
    const std::string url =
        github_releases_url_.empty() ? kGithubReleasesUrl : github_releases_url_;
    spdlog::debug("[UpdateChecker] Requesting ({}): {}", channel, url);
    const auto got = do_http_get(url, kMaxGithubReleaseListBytes, "application/vnd.github.v3+json");

    if (cancelled_)
        return false;

    error = github_answer_error(got);
    if (!error.empty())
        return false;

    if (!parse(got.body, info, error, this_build_release_asset_keys()))
        return false;
    spdlog::debug("[UpdateChecker] {}: GitHub offers {}", channel, info.tag_name);
    verify_github_release(info, channel);
    return true;
}

void UpdateChecker::verify_github_release(ReleaseInfo& info, std::string_view channel) {
    const helix::release_signature::ChannelKeys keys{cached_release_pubkey_, cached_dev_pubkey_,
                                                     cached_release_pq_pubkeys_,
                                                     cached_dev_pq_pubkeys_};
    info = helix::verify_github_fallback_release(info, HELIX_VERSION, channel,
                                                 cancellable_http_get(cancelled_), keys,
                                                 this_build_release_asset_keys());
}

bool UpdateChecker::fetch_dev_release(ReleaseInfo& info, std::string& error) {
    std::string dev_url = cached_dev_url_;
    if (!dev_url.empty()) {
        if (dev_url.find("http://") != 0 && dev_url.find("https://") != 0) {
            error = "Dev URL must use http:// or https:// scheme";
            return false;
        }

        if (dev_url.back() != '/') {
            dev_url += '/';
        }
        return fetch_verified_manifest(dev_url + "manifest.json", "dev", info, error) ==
               ManifestFetch::Ok;
    }

    const auto r2 = fetch_r2_manifest("dev", info, error);
    if (r2 != ManifestFetch::Unreachable)
        return r2 == ManifestFetch::Ok;
    spdlog::debug("[UpdateChecker] R2 dev fetch failed ({}), falling back to GitHub", error);
    return fetch_github_list_release("dev", &helix::parse_github_dev_release, info, error);
}

void UpdateChecker::report_fetched_release(ReleaseInfo info, const std::string& current_version) {
    const auto outcome = helix::decide_check_outcome(current_version, info);
    info.is_downgrade = outcome.is_downgrade;
    switch (outcome.status) {
    case Status::UpdateAvailable:
        spdlog::info("[UpdateChecker] {}: {} -> {}",
                     info.is_downgrade ? "Channel is behind (downgrade offered)"
                                       : "Update available",
                     current_version, info.version);
        report_result(Status::UpdateAvailable, info, "");
        break;
    case Status::Error:
        // The user-visible text is composed on the main thread; this one is the
        // untranslated diagnostic that lands in logs and bundles.
        if (outcome.refusal == helix::CheckRefusal::Unverified) {
            spdlog::warn("[UpdateChecker] v{} was found only through the GitHub fallback; no "
                         "signed manifest vouches for it, so it is not offered",
                         info.version);
            report_result(Status::Error, info,
                          "v" + info.version + " unverified: release server unreachable");
        } else {
            spdlog::warn("[UpdateChecker] Release {} has no build for {}", info.version,
                         describe_asset_keys(this_build_release_asset_keys()));
            report_result(Status::Error, info,
                          "no build for " + this_board_display_name() + " in v" + info.version);
        }
        break;
    default:
        spdlog::info("[UpdateChecker] Already up to date ({})", current_version);
        // Pass info even for UpToDate so callbacks (e.g., --release-notes) can access it
        report_result(Status::UpToDate, info, "");
        break;
    }
}
