// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file update_checker.cpp
 * @brief Async update checker implementation
 *
 * SAFETY:
 * - A download started from the UI follows the user's confirmation; the
 *   Automatic updates scheduler (auto_update_tick()) starts its own when that
 *   setting is on
 * - Downloads are blocked while a print is in progress
 * - All errors are caught and logged, never thrown
 * - Network failures are gracefully handled
 * - Rate limited to avoid hammering GitHub API
 */

#include "system/update_checker.h"

#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/file_io.h"
#include "core/log_redact.h"
#include "core/observer_factory.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "env_knobs.h"
#include "firmware_update_check.h"
#include "helix_install_roots.h"
#include "helix_thread.h"
#include "helix_version.h"
#include "host_identity.h"
#include "hv/requests.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "install_provenance.h"
#include "json_utils.h"
#include "klipper_config_includes.h"
#include "lvgl.h"
#include "moonraker_config_manager.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "replace_method_callback.h"
#include "runtime_config.h"
#include "spdlog/spdlog.h"
#include "system/child_process.h"
#include "system/config_trust.h"
#include "system/helix_paths.h"
#include "system/log_path_probe.h"
#include "system/moonraker_local_probe.h"
#include "system/release_signature.h"
#include "system/sha256_util.h"
#include "system/telemetry_manager.h"
#include "system/tls_trust.h"
#include "system/update_rollback.h"
#include "system_power.h"
#include "system_settings_manager.h"
#include "update_manager_status.h"
#include "utils/network_validation.h"

#include <cctype>
#ifdef __ANDROID__
#include "system/android_update_source.h"
#endif
#include "platform_build.h"
#ifdef HELIX_SANDBOXED_APP_BUILD
#include "system/platform_https.h"
#endif
#include "platform_info.h"
#include "platform_table.h"
#include "version.h"

#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "hv/json.hpp"

// Compile-time installer filename from Makefile (-DINSTALLER_FILENAME=...)
#ifndef INSTALLER_FILENAME
#define INSTALLER_FILENAME "install.sh"
#endif

using namespace helix;

using json = nlohmann::json;

namespace {

constexpr const char* kGithubApiUrl =
    "https://api.github.com/repos/prestonbrown/helixscreen/releases/latest";

/// GitHub API URL for all releases (beta channel uses this)
constexpr const char* kGithubReleasesUrl =
    "https://api.github.com/repos/prestonbrown/helixscreen/releases";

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
/// GitHub's releases/latest answer: one release, about 70 KB.
constexpr size_t kMaxGithubReleaseBytes = 1u << 20;
/// GitHub's releases list: a page of 30 releases with their notes, about 2.6 MB.
constexpr size_t kMaxGithubReleaseListBytes = 8u << 20;
/// CHANGELOG.md: about 1 MB, growing with each release.
constexpr size_t kMaxChangelogBytes = 8u << 20;

constexpr int kHttpTimeoutSeconds = 30;

/// Where the "Update Rolled Back" notice waits until it has been seen.
constexpr const char* kRollbackNoticeKey = "/update/rollback_notice";
// The release the scheduler last installed successfully. It survives the restart the install
// causes, so a build that reports a version other than its release's is not reinstalled.
constexpr const char* kAutoInstalledVersionKey = "/update/auto_installed_version";
/// The version an install plan carries when no release is cached.
constexpr const char* kUncachedVersion = "unknown";
/// A sentinel younger than this may still be answering helixscreen-update.service's
/// sentinel check, ten seconds after the tree changed.
constexpr int kFreshSentinelSeconds = 30;
/// How long the notice must be on screen before it is forgotten.
constexpr int kRollbackNoticeSeconds = 120;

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

/// Pre-update backup paths (fallback tier, defined in app_constants.h)
using app_constants::update::config_backup_fallback;
using app_constants::update::env_backup_fallback;

std::string json_string_or_empty(const json& j, const std::string& key) {
    return helix::json_util::safe_string(j, key.c_str());
}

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

/**
 * @brief Extract a version's section from CHANGELOG.md content
 *
 * Parses Keep a Changelog format: finds "## [version]" header and returns
 * everything until the next "## [" header or end of content.
 */
std::string extract_changelog_section(const std::string& changelog, const std::string& version) {
    std::string needle_bare = "## [" + version + "]";
    std::string needle_v = "## [v" + version + "]";

    size_t start = changelog.find(needle_bare);
    if (start == std::string::npos) {
        start = changelog.find(needle_v);
    }
    if (start == std::string::npos) {
        return "";
    }

    size_t content_start = changelog.find('\n', start);
    if (content_start == std::string::npos) {
        return "";
    }
    content_start++; // skip the newline

    size_t end = changelog.find("\n## [", content_start);
    if (end == std::string::npos) {
        end = changelog.size();
    }

    std::string section = changelog.substr(content_start, end - content_start);
    while (!section.empty() && (section.front() == '\n' || section.front() == '\r')) {
        section.erase(section.begin());
    }
    while (!section.empty() && (section.back() == '\n' || section.back() == '\r')) {
        section.pop_back();
    }
    return section;
}

/**
 * @brief Fetch changelog for a version from CHANGELOG.md on GitHub
 *
 * Fetches the raw CHANGELOG.md from the repo's default branch and extracts
 * the section for the given version. Best-effort: returns empty on failure.
 */
std::string fetch_changelog_for_version(const std::string& version) {
    if (version.empty())
        return "";

    std::string url =
        "https://raw.githubusercontent.com/prestonbrown/helixscreen/main/CHANGELOG.md";

    spdlog::debug("[UpdateChecker] Fetching CHANGELOG.md for v{}", version);
    const auto got = do_http_get(url, kMaxChangelogBytes);

    if (got.status != 200) {
        spdlog::debug("[UpdateChecker] CHANGELOG.md fetch failed (HTTP {}{})", got.status,
                      got.too_large ? ", too large" : "");
        return "";
    }

    auto section = extract_changelog_section(got.body, version);
    if (section.empty()) {
        spdlog::debug("[UpdateChecker] No changelog section found for v{}", version);
    } else {
        spdlog::debug("[UpdateChecker] Got changelog for v{} ({} bytes)", version, section.size());
    }
    return section;
}

constexpr const char* kToolSearchDirs[] = {"/usr/bin", "/bin",           "/usr/sbin",
                                           "/sbin",    "/usr/local/bin", nullptr};

/// Walk kToolSearchDirs for an executable `name`. Returns absolute path on
/// the first hit, empty string when nothing is found.
std::string find_tool_path(const std::string& name) {
    for (int i = 0; kToolSearchDirs[i]; ++i) {
        std::string path = std::string(kToolSearchDirs[i]) + "/" + name;
        if (access(path.c_str(), X_OK) == 0) {
            return path;
        }
    }
    return "";
}

/**
 * @brief Resolve a system tool to an absolute path, falling back to bare name.
 *
 * Searches well-known absolute locations before falling back to the bare name
 * (which relies on $PATH). This is critical for systemd services: they run
 * with a minimal PATH that may not include /usr/bin or /bin, so bare-name
 * execvp calls for tar/cp/gunzip silently fail with exit code 127.
 *
 * @param name Tool name (e.g., "tar", "cp", "gunzip")
 * @return Full absolute path if found, bare name as fallback (relies on $PATH)
 */
std::string resolve_tool(const std::string& name) {
    auto path = find_tool_path(name);
    if (!path.empty()) {
        return path;
    }
    spdlog::warn("[UpdateChecker] resolve_tool: '{}' not found in standard paths, using bare name",
                 name);
    return name; // fallback: rely on PATH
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

int UpdateChecker::safe_exec(const std::vector<std::string>& args, const ChildEnvironment& base_env,
                             bool capture_stderr) {
    if (args.empty()) {
        return -1;
    }

    // Built before the fork: the child of this threaded process may not
    // allocate or call setenv(). Tools like tar and gunzip spawn subprocesses
    // (gzip, sh) that need PATH, and systemd services may clear it entirely.
    ChildEnvironment env = base_env;
    env.ensure_path();
    // A bare name is looked up here, on the child's PATH (e.g. gunzip on BusyBox).
    const std::string program = env.find_program(args[0]);
    if (program.empty()) {
        spdlog::error("[UpdateChecker] '{}' is not on PATH; not running it", args[0]);
        return 127;
    }
    std::vector<const char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);

    int stderr_pipe[2] = {-1, -1};
    if (capture_stderr) {
        if (pipe(stderr_pipe) < 0) {
            capture_stderr = false; // fall back to /dev/null
        }
    }

    ChildIo io;
    io.stderr_fd = capture_stderr ? stderr_pipe[1] : -1;
    const pid_t pid = spawn_child(program.c_str(), argv.data(), env.envp(), io);
    if (capture_stderr) {
        close(stderr_pipe[1]); // the child holds its own copy
    }
    if (pid < 0) {
        spdlog::error("[UpdateChecker] Could not start {}: {}", program, strerror(errno));
        if (capture_stderr) {
            close(stderr_pipe[0]);
        }
        return -1;
    }

    std::string stderr_output;
    if (capture_stderr) {
        char buf[1024];
        ssize_t n;
        while ((n = read(stderr_pipe[0], buf, sizeof(buf) - 1)) > 0) {
            buf[n] = '\0';
            stderr_output.append(buf, static_cast<size_t>(n));
            if (stderr_output.size() > 4096)
                break; // cap captured output
        }
        close(stderr_pipe[0]);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        spdlog::error("[UpdateChecker] waitpid() failed: {}", strerror(errno));
        return -1;
    }

    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    if (capture_stderr && exit_code != 0 && !stderr_output.empty()) {
        while (!stderr_output.empty() &&
               (stderr_output.back() == '\n' || stderr_output.back() == '\r')) {
            stderr_output.pop_back();
        }
        spdlog::error("[UpdateChecker] stderr from '{}': {}", args[0], stderr_output);
    }

    return exit_code;
}

const char* UpdateChecker::suppression_reason(bool disable_flag_truthy, bool externally_managed) {
    if (disable_flag_truthy) {
        return "firmware-managed (HELIX_DISABLE_AUTO_UPDATES is set)";
    }
    if (externally_managed) {
        return "firmware-managed (this platform's default; "
               "HELIX_DISABLE_AUTO_UPDATES=0 turns self-update back on)";
    }
    return "install tree not writable and root not obtainable";
}

const char* UpdateChecker::install_suppression_reason() {
    return suppression_reason(helix::env_flag("HELIX_DISABLE_AUTO_UPDATES"),
                              updates_externally_managed());
}

/**
 * Clean up a stale .old backup directory left by a previous update.
 *
 * When the in-app updater runs install.sh under systemd's NoNewPrivileges
 * constraint, the cleanup_old_install step can fail silently (sudo is blocked).
 * This leaves a helixscreen.old directory that wastes disk space. A .old kept
 * for the launcher's rollback guard is not stale: it stays while the guard is
 * armed, and the guard removes it once the new version is healthy.
 */
void UpdateChecker::cleanup_stale_old_install(const std::string& install_root) {
    if (install_root.empty()) {
        return;
    }

    std::string old_dir = install_root + ".old";
    struct stat st {};
    if (stat(old_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return; // no .old directory
    }
    if (helix::update::rollback_guard_armed()) {
        spdlog::info("[UpdateChecker] Keeping {}: the rollback guard is armed", old_dir);
        return;
    }

    spdlog::info("[UpdateChecker] Found stale backup from previous update: {}", old_dir);

    const std::string rm_bin = resolve_tool("rm");
    const ChildEnvironment env = ChildEnvironment::snapshot();
    int ret = UpdateChecker::safe_exec({rm_bin, "-rf", old_dir}, env);
    if (ret == 0) {
        spdlog::info("[UpdateChecker] Cleaned up stale backup: {}", old_dir);
    } else {
        spdlog::warn("[UpdateChecker] Could not remove stale backup {} (exit {})", old_dir, ret);
    }

    // Rolling backups in /var/lib/ and $HOME/.helixscreen/ are maintained by Config::save()
    // and Config::init() — do NOT delete them here. They protect against Moonraker
    // wiping the install directory during updates.
}

namespace {

/**
 * @brief Extract a single member from a .tar.gz tarball.
 *
 * Tries GNU tar xzf first; falls back to cp+gunzip+tar for BusyBox compat.
 * The fallback avoids gunzip -k (keep-original) which is absent on older BusyBox.
 *
 * @param tarball_path  Path to the .tar.gz file
 * @param extract_dir   Directory to extract into
 * @param tar_member    Archive member path (e.g., "helixscreen/install.sh")
 * @return 0 on success, non-zero on failure
 */
int extract_tar_member(const std::string& tarball_path, const std::string& extract_dir,
                       const std::string& tar_member, const ChildEnvironment& env) {
    const std::string tar_bin = resolve_tool("tar");

    // Try GNU tar first (handles -z natively on most systems)
    auto ret = UpdateChecker::safe_exec(
        {tar_bin, "xzf", tarball_path, "-C", extract_dir, tar_member}, env);
    if (ret == 0) {
        return 0;
    }

    // BusyBox tar may not support the -z flag for gzip decompression.
    // Fallback: copy the tarball and decompress the copy with gunzip -f.
    // We deliberately avoid gunzip -k (keep-original) because that flag is
    // absent from older BusyBox gunzip builds (pre-1.30 era), which is exactly
    // the environment where we need this fallback to succeed.
    const std::string cp_bin = resolve_tool("cp");
    const std::string gunzip_bin = resolve_tool("gunzip");

    std::string tmp_copy = extract_dir + "/tmp_copy.tar.gz";
    if (UpdateChecker::safe_exec({cp_bin, tarball_path, tmp_copy}, env) == 0) {
        if (UpdateChecker::safe_exec({gunzip_bin, "-f", tmp_copy}, env) == 0) {
            std::string tmp_tar = extract_dir + "/tmp_copy.tar";
            ret = UpdateChecker::safe_exec({tar_bin, "xf", tmp_tar, "-C", extract_dir, tar_member},
                                           env);
            std::remove(tmp_tar.c_str());
        } else {
            std::remove(tmp_copy.c_str());
        }
    }
    return ret;
}

/// python3 snippet: extract argv[2] from zip argv[1] into argv[3], restoring the
/// member's unix mode bits (zipfile.extract() drops them) and forcing the exec
/// bit on bin/* and *.sh so an extracted installer or binary is runnable.
constexpr const char* kPyExtractScript =
    "import os, stat, sys, zipfile\n"
    "zip_path, member, destdir = sys.argv[1], sys.argv[2], sys.argv[3]\n"
    "try:\n"
    "    with zipfile.ZipFile(zip_path) as zf:\n"
    "        info = zf.getinfo(member)\n"
    "        zf.extract(info, destdir)\n"
    "        target = os.path.join(destdir, info.filename)\n"
    "        mode = (info.external_attr >> 16) & 0o777\n"
    "        if mode:\n"
    "            os.chmod(target, mode)\n"
    "        parts = info.filename.split('/')\n"
    "        if member.endswith('.sh') or (len(parts) > 1 and parts[0] == 'bin'):\n"
    "            st = os.stat(target).st_mode\n"
    "            os.chmod(target, st | stat.S_IXUSR)\n"
    "except Exception:\n"
    "    sys.exit(1)\n";

/// True if path ends with ".zip" (case-sensitive — we only produce lowercase).
bool path_is_zip(const std::string& path) {
    if (path.size() < 4) {
        return false;
    }
    return path.compare(path.size() - 4, 4, ".zip") == 0;
}

/// Log-and-flush macros for install diagnostics. Ensures every message reaches
/// journalctl immediately — spdlog buffers by default and a systemd cgroup kill
/// during self-update can lose all buffered output.
// NOLINTBEGIN(cppcoreguidelines-macro-usage)
#define FLOG(level, ...)                                                                           \
    do {                                                                                           \
        spdlog::level(__VA_ARGS__);                                                                \
        spdlog::default_logger()->flush();                                                         \
    } while (false)
#define flog_info(...) FLOG(info, __VA_ARGS__)
#define flog_warn(...) FLOG(warn, __VA_ARGS__)
#define flog_error(...) FLOG(error, __VA_ARGS__)
#define flog_debug(...) FLOG(debug, __VA_ARGS__)
// NOLINTEND(cppcoreguidelines-macro-usage)

/// Strip ANSI escape sequences (\033[...m) for display in the UI
std::string strip_ansi_codes(const std::string& s) {
    std::string clean;
    clean.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\033' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && s[i] != 'm')
                ++i;
        } else {
            clean += s[i];
        }
    }
    return clean;
}

} // anonymous namespace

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

namespace {

/// A signed manifest and its two signature files, as fetched.
struct SignedManifestFetch {
    HttpGetResult manifest;
    FetchedSignatures sigs; ///< statuses 0 also when the signatures were never asked for
};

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

} // namespace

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
    spdlog::info("[UpdateChecker] {} signature verified for {}", manifest_url, channel);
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

// Singleton Instance

UpdateChecker& UpdateChecker::instance() {
    static UpdateChecker instance;
    return instance;
}

UpdateChecker::~UpdateChecker() {
    // NOTE: Don't use spdlog here - during exit(), spdlog may already be destroyed
    // which causes a crash. Just silently clean up.

    // Signal cancellation to any running threads
    cancelled_ = true;
    if (download_worker_) {
        download_worker_->cancelled.store(true);
    }
    shutting_down_ = true;

    // Application shutdown calls stop_auto_check() explicitly, so this only
    // matters on a path that skips it. Silent (no spdlog) and self-guarding on
    // lv_is_initialized(), which is what makes it safe from a static's destructor.
    cancel_auto_check_timer();

    // MUST join threads if joinable, regardless of status.
    // A completed check still has a joinable thread.
    // Destroying a joinable std::thread without join() calls std::terminate()!
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    // Bounded, then detach — see reap_download_thread(). shutdown() normally
    // got here first; this only matters on a path that skipped it, where an
    // unconditional join would stall process exit for up to an hour.
    reap_download_thread(std::chrono::milliseconds(250));
}

// Lifecycle

void UpdateChecker::init() {
    if (initialized_) {
        return;
    }

    // Reset cancellation flags from any previous shutdown
    shutting_down_ = false;
    cancelled_ = false;

    init_subjects();

    // Snapshot the Config-derived settings while we are provably on the main
    // thread, so the debug bundle can report channel/manifest URL from its
    // worker thread even when no check has ever run.
    refresh_config_snapshot();

    // Clean up stale .old backup from a previous in-app update that may have
    // failed to remove it (e.g., NoNewPrivileges blocked sudo rm).
    cleanup_stale_old_install(app_get_writable_install_root());

    // Repair a stale/missing asset_name in release_info.json before anything can
    // ask Moonraker to update us. Self-healing is the point: an install with a
    // bad asset_name cannot receive the fix through the channel it breaks
    // (prestonbrown/helixscreen#993).
    repair_release_info(app_get_writable_install_root());

    spdlog::debug("[UpdateChecker] Initialized");
    initialized_ = true;
}

void UpdateChecker::shutdown() {
    if (!initialized_) {
        return;
    }

    spdlog::debug("[UpdateChecker] Shutting down");

    stop_auto_check();

    cancelled_ = true;
    if (download_worker_) {
        download_worker_->cancelled.store(true);
    }
    shutting_down_ = true;

    if (worker_thread_.joinable()) {
        spdlog::debug("[UpdateChecker] Joining worker thread");
        worker_thread_.join();
    }

    // Bounded, then detach: the worker may still be inside trusted_download(),
    // whose timeout is 3600 seconds, and a plain join would hold Quit/Restart
    // that long.
    if (download_thread_.joinable()) {
        spdlog::debug("[UpdateChecker] Reaping download thread");
        reap_download_thread(std::chrono::seconds(1));
    }

    // Clear callback to prevent stale references, and drop the diagnostics
    // snapshot — once the checker is down, a stale channel/URL would read as
    // live config in a debug bundle. init() takes a fresh one.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_callback_ = nullptr;
        config_snapshot_ = {};
        // The download state describes the run that just ended; the next init()
        // starts at Idle like the subjects it recreates.
        download_status_ = DownloadStatus::Idle;
        download_progress_ = 0;
        download_error_.clear();
    }

    // A sync waiting for a job to end must not start after shutdown.
    moonraker_sync_after_job_.reset();

    if (subjects_initialized_) {
        // Expire any worker-thread callback still queued on the UpdateQueue
        // before the subjects it writes are torn down (#1165, #1146).
        async_lifetime_.invalidate();

        subjects_.deinit_all();
        subjects_initialized_ = false;
    }

    initialized_ = false;
    spdlog::debug("[UpdateChecker] Shutdown complete");
}

// Subject Accessors

lv_subject_t* UpdateChecker::status_subject() {
    return &status_subject_;
}
lv_subject_t* UpdateChecker::version_text_subject() {
    return &version_text_subject_;
}

void UpdateChecker::render_version_text() {
    switch (shown_.status) {
    case Status::Checking:
        lv_subject_set_string(&version_text_subject_, lv_tr("Checking..."));
        return;
    case Status::UpdateAvailable:
        // A downgrade is not "available" in the usual sense: say what it
        // actually does, so the row does not read as a routine update when the
        // channel is behind this install.
        snprintf(version_text_buf_, sizeof(version_text_buf_),
                 shown_.is_downgrade ? lv_tr("Switch to v%s") : lv_tr("v%s available"),
                 shown_.version.c_str());
        break;
    case Status::UpToDate:
        lv_subject_set_string(&version_text_subject_, lv_tr("Up to date"));
        return;
    case Status::Error: {
        std::string reason;
        switch (shown_.refusal) {
        case helix::CheckRefusal::NoBuild:
            reason = no_build_message(shown_.version, this_board_display_name());
            break;
        case helix::CheckRefusal::Unverified:
            reason = unverified_release_message(shown_.version);
            break;
        case helix::CheckRefusal::None:
            reason = shown_.error;
            break;
        }
        snprintf(version_text_buf_, sizeof(version_text_buf_), lv_tr("Error: %s"), reason.c_str());
        break;
    }
    case Status::Idle:
        lv_subject_set_string(&version_text_subject_,
                              fmt::format(lv_tr("Version {}"), HELIX_VERSION).c_str());
        return;
    }
    lv_subject_set_string(&version_text_subject_, version_text_buf_);
}

void UpdateChecker::on_language_changed() {
    if (subjects_initialized_) {
        render_version_text();
    }
}
lv_subject_t* UpdateChecker::new_version_subject() {
    return &new_version_subject_;
}
lv_subject_t* UpdateChecker::download_status_subject() {
    return &download_status_subject_;
}
lv_subject_t* UpdateChecker::download_progress_subject() {
    return &download_progress_subject_;
}
lv_subject_t* UpdateChecker::download_text_subject() {
    return &download_text_subject_;
}
lv_subject_t* UpdateChecker::release_notes_subject() {
    return &release_notes_subject_;
}
lv_subject_t* UpdateChecker::changelog_visible_subject() {
    return &changelog_visible_subject_;
}

// Download Getters

bool UpdateChecker::download_in_flight() const {
    return download_worker_ && download_worker_->active.load();
}

UpdateChecker::DownloadStatus UpdateChecker::get_download_status() const {
    return download_status_.load();
}

int UpdateChecker::get_download_progress() const {
    return download_progress_.load();
}

std::string UpdateChecker::get_download_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return download_error_;
}

// Safety floor: even if the remote claims a tiny size, never accept a
// candidate dir below this. Small enough to allow CI fixtures to pass while
// large enough that a near-full embedded device doesn't slip through.
static constexpr uint64_t kDownloadSpaceFloorBytes = 50ULL * 1024 * 1024;

// What install.sh's extract_release asks of the staging directory's
// filesystem with the archive already on disk: this many times the archive,
// plus a margin (scripts/lib/installer/release.sh). The staging
// directory sits beside the download, so both land on one filesystem.
constexpr uint64_t kInstallerExtractFactor = 2;
constexpr uint64_t kInstallerExtractMarginBytes = 20ULL * 1024 * 1024;
// Room on top of that for the installer's whole-megabyte arithmetic, which
// rounds the archive up and the free space down, and for the install.sh it
// extracts beside the archive before its own check.
constexpr uint64_t kInstallerSlackBytes = 8ULL * 1024 * 1024;
// The largest archive a current release ships (x86, 105 MB in 1.2.0-alpha.12), rounded
// up: what an unknown remote size is taken to be. Bump when archives grow.
constexpr uint64_t kLargestReleaseArchiveBytes = 110ULL * 1024 * 1024;
// Used when the caller doesn't know the remote size (a manifest asset that
// lists neither size nor zip_size): the rule below for that largest archive.
static constexpr uint64_t kDownloadSpaceDefaultBytes =
    kLargestReleaseArchiveBytes * (1 + kInstallerExtractFactor) + kInstallerExtractMarginBytes;

/// The device's host name and the login it runs under, for scrubbing text bound
/// for telemetry. From the environment, not getpwuid(): a static glibc build
/// cannot load NSS.
static std::vector<std::string> device_identifiers(const ChildEnvironment& env) {
    std::vector<std::string> ids;
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0])
        ids.emplace_back(host);
    for (const char* var : {"USER", "LOGNAME", "SUDO_USER"}) {
        const char* v = env.get(var);
        if (v && *v && std::string(v) != "root")
            ids.emplace_back(v);
    }
    if (const char* home = env.get("HOME"); home && *home) {
        std::string h(home);
        const std::string leaf = h.substr(h.find_last_of('/') + 1);
        if (!leaf.empty() && leaf != "root")
            ids.push_back(leaf);
    }
    return ids;
}

// The filename used to stage the downloaded archive, in whichever directory
// get_download_path() picks. The name matches whatever format the release URL
// points at: zips keep a .zip extension so downstream
// extract_installer_from_tarball() can dispatch on the path. get_download_path()
// always returns the tar.gz name; do_download() rewrites the path when the URL
// is a .zip (see below).
// Dot-prefixed so the whole derived family (the .zip twin, the .download
// partial, the .validate and .installer scratch dirs) lands hidden wherever the
// free-space search puts it. On boards whose gcodes root IS the data partition
// (the AD5M symlinks /data whole into it) a plainly named archive shows up in
// the user's print-file picker for the whole update.
static const char* const kDownloadFilename = ".helixscreen-update.tar.gz";
static const char* const kDownloadFilenameZip = ".helixscreen-update.zip";

uint64_t UpdateChecker::required_download_space_bytes(uint64_t download_bytes) {
    if (download_bytes == 0) {
        return kDownloadSpaceDefaultBytes + kInstallerSlackBytes;
    }
    // The archive, then what the installer needs beside it to extract. Asking
    // for less passes the download and fails the install afterwards.
    const uint64_t need = download_bytes * (1 + kInstallerExtractFactor) +
                          kInstallerExtractMarginBytes + kInstallerSlackBytes;
    return need < kDownloadSpaceFloorBytes ? kDownloadSpaceFloorBytes : need;
}

std::string UpdateChecker::install_failure_detail(const std::vector<std::string>& lines) {
    std::string bracket_error, error, warning;
    for (const auto& raw : lines) {
        const std::string line = strip_ansi_codes(raw);
        // A step that completed outlived whatever it logged: errors from
        // best-effort steps before it are not why the install stopped.
        if (line.find(" ... ok") != std::string::npos) {
            bracket_error.clear();
            error.clear();
            warning.clear();
            continue;
        }
        // run_logged's "<command> failed (exit N):" carries no [ERROR] tag.
        if (line.find("[ERROR]") != std::string::npos ||
            line.find(" failed (exit ") != std::string::npos) {
            // A refusal block is cause-first, advice-after; the first
            // substantive line is the cause, and a bare "[ERROR]" separator
            // names nothing.
            const auto tag = line.find("[ERROR]");
            const bool substantive = line.find(" failed (exit ") != std::string::npos ||
                                     (tag != std::string::npos &&
                                      line.find_first_not_of(" \t", tag + 7) != std::string::npos);
            if (substantive && bracket_error.empty()) {
                bracket_error = line;
            }
        }
        if (line.find("ERROR") != std::string::npos || line.find("FAILED") != std::string::npos) {
            error = line;
        } else if (line.find("WARNING") != std::string::npos) {
            warning = line;
        }
    }
    std::string detail =
        !bracket_error.empty() ? bracket_error : (!error.empty() ? error : warning);
    detail.erase(0, detail.find_first_not_of(" \t"));
    return detail;
}

std::string
UpdateChecker::install_failure_telemetry_detail(const std::vector<std::string>& lines,
                                                const std::vector<std::string>& identifiers) {
    constexpr size_t kMaxTelemetryDetail = 120;
    return helix::redact::telemetry_text(install_failure_detail(lines), identifiers,
                                         kMaxTelemetryDetail);
}

std::string UpdateChecker::telemetry_release_host(const std::string& host) {
    static constexpr const char* kReleaseHosts[] = {
        "releases.helixscreen.org",
        "dl.helixscreen.org",
        "helixscreen.org",
        "github.com",
        "api.github.com",
        "codeload.github.com",
        "objects.githubusercontent.com",
        "release-assets.githubusercontent.com",
        "raw.githubusercontent.com",
    };
    if (host.empty())
        return host;
    std::string lower = host;
    for (auto& c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* known : kReleaseHosts)
        if (lower == known)
            return lower;
    return "other";
}

std::string UpdateChecker::service_dest_probe_error(const std::string& init_dir) {
    if (init_dir.empty()) {
        return "";
    }
    // A NEW file per attempt: an in-place overwrite of an existing file needs
    // no fresh blocks and succeeds on a full filesystem, which would read as
    // "has room". The pid in the name keeps a crashed probe's leftover from
    // being the file a later attempt truncates.
    const std::string probe = init_dir + "/.helixscreen-space-probe." + std::to_string(getpid());
    FILE* f = std::fopen(probe.c_str(), "wb");
    if (f == nullptr) {
        spdlog::warn("[UpdateChecker] Service destination probe could not create {}: {}", probe,
                     strerror(errno));
        return fmt::format(lv_tr("Error: cannot write the service file in {}"), init_dir);
    }
    std::fputs("probe\n", f);
    const bool clean = std::ferror(f) == 0;
    const bool closed = std::fclose(f) == 0;
    std::remove(probe.c_str());
    if (clean && closed) {
        return "";
    }
    spdlog::warn("[UpdateChecker] Service destination probe failed to write {}", probe);
    return fmt::format(lv_tr("Error: cannot write the service file in {}"), init_dir);
}

bool UpdateChecker::service_definition_installed(const std::string& init_dir) {
    if (init_dir.empty()) {
        return false;
    }
    std::error_code ec;
    for (std::filesystem::directory_iterator it(init_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (helix::install_provenance::is_service_definition_name(it->path().filename().string())) {
            return true;
        }
    }
    return false;
}

bool UpdateChecker::update_writes_service_dest(bool is_root, bool systemd_init) {
    return is_root && !systemd_init;
}

std::string UpdateChecker::init_service_dest_dir() {
    // Same resolution order as install.sh's detect_init_system: systemd when
    // it is running, else SysV. Empty means this host has no init destination
    // we know (a dev machine) and the installer's own pre-flight decides.
    struct stat st {};
    if (helix::host_runs_systemd() && stat("/etc/systemd/system", &st) == 0 &&
        S_ISDIR(st.st_mode)) {
        return "/etc/systemd/system";
    }
    if (stat("/etc/init.d", &st) == 0 && S_ISDIR(st.st_mode)) {
        return "/etc/init.d";
    }
    return "";
}

std::string UpdateChecker::download_filename_for_url(const std::string& url) {
    return path_is_zip(url) ? kDownloadFilenameZip : kDownloadFilename;
}

namespace {

// True if `child` is within-or-equal-to `parent` (both already stripped of
// trailing slashes): child == parent, or child starts with parent + "/".
bool is_within_or_equal(const std::string& child, const std::string& parent) {
    if (parent.empty()) {
        return false;
    }
    if (child == parent) {
        return true;
    }
    return child.rfind(parent + "/", 0) == 0;
}

} // namespace

std::string UpdateChecker::compute_update_staging_dir(const std::string& tarball_path,
                                                      const std::string& install_root) {
    std::string base = helix::paths::dirname(tarball_path);

    // SAFETY: the staging dir must live OUTSIDE install_root. TMP_DIR is
    // rm -rf'd on installer cleanup, and the installer's --update flow does
    // dotfile `rm -rf` inside INSTALL_DIR plus `mv INSTALL_DIR ...` on the
    // atomic-swap path — a staging dir under INSTALL_DIR would be deleted or
    // relocated out from under the extracted new tree. When the download dir
    // sits within-or-equal-to the install root (the common self-update case
    // where both are e.g. /home/pi/helixscreen), relocate the base to the
    // install root's PARENT — a sibling of the install dir on the same
    // partition. The ancestor case (base is already a parent of install_root)
    // is left untouched: it's already a sibling location.
    const std::string norm_root = helix::paths::strip_trailing_slash(install_root);
    const std::string norm_base = helix::paths::strip_trailing_slash(base);
    if (!norm_root.empty() && is_within_or_equal(norm_base, norm_root)) {
        base = helix::paths::dirname(norm_root);
        if (base.empty()) {
            base = ".";
        }
    }

    // ALWAYS a dot-prefixed subdir, never the bare dir. The installer removes
    // TMP_DIR with rm -rf on cleanup, so the path handed to it must be a
    // directory that holds nothing but this update's staging files.
    static constexpr const char* kStagingName = ".helix-update-staging";
    if (base == "/") {
        return std::string("/") + kStagingName;
    }
    return base + "/" + kStagingName;
}

std::vector<std::string> UpdateChecker::download_dir_candidates(const ChildEnvironment& env) {
    std::vector<std::string> candidates;

    // Install root partition: on most embedded devices it sits on the largest
    // dedicated user partition, e.g. CC1 /user-resource (~6 GB), Snapmaker U1
    // /userdata, K1 /usr/data, K2 /mnt/UDISK. The standard temp/data
    // fallbacks below routinely miss this because they assume FHS layout.
    // We add both the install dir and its parent: both yield the same
    // f_bavail (same filesystem), but the parent helps when an installer
    // tightens permissions on the install dir itself.
    const std::string install_root = app_get_writable_install_root();
    if (!install_root.empty()) {
        candidates.emplace_back(install_root);
        const auto last_slash = install_root.find_last_of('/');
        if (last_slash != std::string::npos && last_slash > 0) {
            candidates.emplace_back(install_root.substr(0, last_slash));
        }
    }

    // Environment variables next
    for (const char* env_name : {"TMPDIR", "TMP", "TEMP"}) {
        const char* val = env.get(env_name);
        if (val != nullptr && val[0] != '\0') {
            candidates.emplace_back(val);
        }
    }

    const char* home = env.get("HOME");
    if (home != nullptr && home[0] != '\0') {
        candidates.emplace_back(home);
    }

    candidates.emplace_back("/tmp");
    candidates.emplace_back("/var/tmp");
    candidates.emplace_back("/mnt/tmp");

    // Persistent storage (embedded devices often have more room here)
    candidates.emplace_back("/data");
    candidates.emplace_back("/mnt/data");
    candidates.emplace_back("/usr/data");

    // Home variants (embedded devices with root user)
    candidates.emplace_back("/root");
    candidates.emplace_back("/home/root");
    return candidates;
}

std::string UpdateChecker::get_download_path(const ChildEnvironment& env, DownloadPathDiag* diag,
                                             uint64_t threshold_bytes) {
    if (threshold_bytes == 0) {
        threshold_bytes = kDownloadSpaceDefaultBytes;
    } else if (threshold_bytes < kDownloadSpaceFloorBytes) {
        threshold_bytes = kDownloadSpaceFloorBytes;
    }
    // Candidate directories, checked exhaustively — we pick the one with
    // the MOST free space so we don't fill up a tiny tmpfs or crowd out
    // gcode storage on an embedded device.
    const std::vector<std::string> candidates = download_dir_candidates(env);

    // Evaluate all candidates — pick the one with the most free space.
    // Track best across all writable dirs (even those below threshold) so we
    // can produce an actionable error message when no candidate qualifies.
    std::string best_dir; // best dir meeting threshold (used for return)
    uint64_t best_space = 0;
    std::string best_dir_overall; // best writable dir regardless of threshold (for diag)
    uint64_t best_space_overall = 0;

    for (const auto& dir : candidates) {
        if (!helix::paths::is_writable_dir(dir)) {
            spdlog::debug("[UpdateChecker] Skipping {} (not writable)", dir);
            continue;
        }

        auto space = helix::paths::available_space(dir);

        if (space > best_space_overall) {
            best_space_overall = space;
            best_dir_overall = dir;
        }

        if (space < threshold_bytes) {
            // Logged at info: this is the only signal left when an update
            // fails for disk-space reasons, so it is worth the small log cost.
            spdlog::info("[UpdateChecker] Skipping {} ({:.1f} MB free, need {:.0f} MB)", dir,
                         static_cast<double>(space) / (1024.0 * 1024.0),
                         static_cast<double>(threshold_bytes) / (1024.0 * 1024.0));
            continue;
        }

        if (space > best_space) {
            best_space = space;
            best_dir = dir;
        }
    }

    if (diag != nullptr) {
        diag->best_dir = best_dir_overall;
        diag->best_free_bytes = best_space_overall;
        diag->threshold_bytes = threshold_bytes;
    }

    if (best_dir.empty()) {
        spdlog::error("[UpdateChecker] No writable directory with {} MB free space "
                      "(best candidate: {} with {:.1f} MB)",
                      threshold_bytes / (1024 * 1024),
                      best_dir_overall.empty() ? "<none>" : best_dir_overall,
                      static_cast<double>(best_space_overall) / (1024.0 * 1024.0));
        return {}; // Caller must handle empty path
    }

    spdlog::info("[UpdateChecker] Download directory: {} ({:.0f} MB free)", best_dir,
                 static_cast<double>(best_space) / (1024.0 * 1024.0));

    if (best_dir.back() != '/') {
        best_dir += '/';
    }
    return best_dir + kDownloadFilename;
}

std::string UpdateChecker::platform_asset_name() {
    // Unversioned zip matches the release.yml upload layout and the name
    // Moonraker Update Manager looks up via release_info.json's asset_name.
    //
    // Static and single-sourced on purpose (#993): repair_release_info() must
    // compare against the same expression the rest of the code means by
    // "our asset", not a copy of it.
    // A build packaged per board (armv7) was installed from its board's zip, so that is
    // the name; a board with no package of its own has none.
    const std::string key =
        helix::platform::package_asset_key(helix::platform::current_key(), helix::board::current());
    return key.empty() ? std::string() : "helixscreen-" + key + ".zip";
}

std::string UpdateChecker::get_platform_asset_name() const {
    return platform_asset_name();
}

UpdateChecker::ReleaseInfoRepair
UpdateChecker::repair_release_info(const std::string& install_root) {
    if (install_root.empty()) {
        return ReleaseInfoRepair::Absent;
    }

    const std::string path = install_root + "/release_info.json";
    const std::string want = platform_asset_name();
    if (want.empty()) {
        // No package of its own to name: rewriting would only lose the one that is there.
        spdlog::debug("[UpdateChecker] This board has no release asset; {} left as it is", path);
        return ReleaseInfoRepair::NotNeeded;
    }

    // Parse defensively: this is on-disk, user-facing JSON that may be absent,
    // empty, truncated, or not an object.
    json existing = json::object();
    bool have_file = false;
    {
        std::ifstream in(path);
        if (in.is_open()) {
            have_file = true;
            json parsed = json::parse(in, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_discarded()) {
                spdlog::info("[UpdateChecker] {} is not valid JSON — rewriting", path);
            } else if (!parsed.is_object()) {
                spdlog::info("[UpdateChecker] {} is not a JSON object — rewriting", path);
            } else {
                existing = std::move(parsed);
            }
        }
    }

    if (!have_file) {
        // A dev build resolves its install root to the source checkout (the
        // resolver accepts .../build/bin too), so creating the file whenever it
        // is missing would drop an untracked release_info.json into the repo.
        // Only a deployed layout — binary directly under <root>/bin — gets one.
        if (!is_deployed_layout(install_root)) {
            spdlog::debug("[UpdateChecker] No release_info.json at {} and no deployed "
                          "install layout — nothing to repair",
                          path);
            return ReleaseInfoRepair::Absent;
        }
    }

    std::string current;
    if (const auto it = helix::json_util::read_field<std::string>(existing, "asset_name")) {
        current = *it;
    }
    if (current == want) {
        // Already correct — do not touch the file. No boot-time disk churn, and
        // it keeps the repair log line below meaningful when it does appear.
        spdlog::debug("[UpdateChecker] release_info.json asset_name is correct ({})", want);
        return ReleaseInfoRepair::NotNeeded;
    }

    // Preserve every other key (Moonraker tolerates extras), replacing only the
    // fields that are missing or unusable.
    auto sane_field = [&existing](const char* key, const std::string& fallback) {
        const std::string v = helix::json_util::safe_string(existing, key, fallback);
        return v.empty() ? fallback : v;
    };
    json repaired = existing;
    repaired["project_name"] = sane_field("project_name", "helixscreen");
    repaired["project_owner"] = sane_field("project_owner", "prestonbrown");
    repaired["version"] = sane_field("version", std::string("v") + HELIX_VERSION);
    repaired["asset_name"] = want;

    spdlog::info("[UpdateChecker] Repairing release_info.json asset_name: '{}' -> '{}' ({})",
                 current.empty() ? "<missing>" : current, want, path);

    // Resolve symlinks BEFORE renaming. The installer symlinks install-dir files
    // out to printer_data, and rename(2) onto a symlink replaces the symlink
    // itself rather than writing through it (prestonbrown/helixscreen#1176).
    const std::string target_path = helix::paths::write_target(path);

    // Fsync so a power cut on flash-backed storage cannot leave a zero-length
    // file (#943). A read-only rootfs or root-owned install dir is never fatal:
    // the app boots fine, self-update just stays broken until the installer runs.
    if (!helix::text_io::write_file_atomic(target_path,
                                           helix::json_util::safe_dump(repaired) + "\n",
                                           helix::text_io::Durability::Fsync)) {
        spdlog::warn("[UpdateChecker] Cannot repair release_info.json: write {} failed: {}",
                     target_path, strerror(errno));
        return ReleaseInfoRepair::Failed;
    }

    spdlog::info("[UpdateChecker] Repaired release_info.json at {}", target_path);
    return ReleaseInfoRepair::Repaired;
}

void UpdateChecker::report_download_status(DownloadStatus status, int progress,
                                           const std::string& text, const std::string& error) {
    if (shutting_down_.load())
        return;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        download_status_ = status;
        download_progress_ = progress;
        download_error_ = error;
    }

    async_lifetime_.defer("UpdateChecker::set_download_status", [this, status, progress, text]() {
        if (subjects_initialized_) {
            lv_subject_set_int(&download_status_subject_, static_cast<int>(status));
            lv_subject_set_int(&download_progress_subject_, progress);
            lv_subject_set_string(&download_text_subject_, text.c_str());
        }
    });
}

// Download and Install

void UpdateChecker::start_download(InstallOrigin origin) {
    if (shutting_down_.load())
        return;

#ifdef HELIX_PLATFORM_X86_DESKTOP
    // The desktop build never rewrites its own install: Install Update opens the
    // release page (UpdatesSettingsOverlay), and the installer it would run here
    // treats every in-app update as the kiosk flavour.
    spdlog::warn("[UpdateChecker] Download refused: the desktop build updates through its "
                 "installer, not in-app");
    report_download_status(DownloadStatus::Error, 0,
                           lv_tr("Error: This install can't update itself"),
                           "desktop build: install updates with the installer");
    return;
#endif

    // Firmware-managed devices own updates via their own package pipeline, and a
    // read-only / non-writable install tree can't be swapped at all. Never
    // self-download/install in either case — it would fight the firmware's setup
    // or fail the atomic directory rename.
    if (update_install_suppressed()) {
        spdlog::info("[UpdateChecker] Download skipped: installing is suppressed - {}",
                     install_suppression_reason());
        // Must leave a non-Idle status behind. update_download_modal.xml binds
        // every container AND every button row to a NON-ZERO download_status,
        // so returning at Idle leaves the user staring at an empty dialog with
        // no buttons — which reads as "the update prompt froze".
        report_download_status(DownloadStatus::Error, 0,
                               lv_tr("Error: This install can't update itself"),
                               install_suppression_reason());
        return;
    }

    // Safety: refuse download while a job owns the machine. Preparing counts —
    // a user who just committed to a print should not have the CPU and network
    // pulled out from under the pre-start block.
    const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
    if (job_holds_machine(lifecycle)) {
        spdlog::warn("[UpdateChecker] Cannot download update while printing");
        report_download_status(DownloadStatus::Error, 0,
                               lv_tr("Error: Cannot update while printing"),
                               "Stop the print before installing updates");
        TelemetryManager::instance().record_update_failure("print_in_progress", "",
                                                           helix::platform::current_key());
        return;
    }

    // Fail fast where the installer would refuse anyway: the service
    // definition is the one payload piece that lands on the root filesystem,
    // and on boards whose root overlay is full the installer refuses only
    // AFTER the app has downloaded the whole archive. Only where the update
    // writes it (update_writes_service_dest); install.sh's pre-flight remains
    // the authority. A self-update keeps an init script that is already
    // installed, so with one present a failed probe is only worth a warning.
    {
        auto* rc = get_runtime_config();
        if (update_writes_service_dest(geteuid() == 0, helix::host_runs_systemd()) &&
            !(rc && rc->test_mode)) {
            const std::string init_dir = init_service_dest_dir();
            const std::string failure = service_dest_probe_error(init_dir);
            if (!failure.empty() && service_definition_installed(init_dir)) {
                spdlog::warn("[UpdateChecker] {} is full or read-only; continuing, the "
                             "installed service definition is kept as it is",
                             init_dir);
            } else if (!failure.empty()) {
                spdlog::error("[UpdateChecker] Service destination unwritable, not "
                              "downloading: {}",
                              failure);
                report_download_status(DownloadStatus::Error, 0, failure,
                                       "Service destination unwritable before download");
                TelemetryManager::instance().record_update_failure("service_dest_unwritable", "",
                                                                   helix::platform::current_key());
                return;
            }
        }
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (!cached_info_ || cached_info_->download_url.empty()) {
        spdlog::error("[UpdateChecker] start_download() called without cached update info");
        // Unlock before report_download_status (it also acquires mutex_)
        lock.unlock();
        report_download_status(DownloadStatus::Error, 0, lv_tr("Error: No update available"),
                               "No update information cached");
        TelemetryManager::instance().record_update_failure("no_cached_update", "",
                                                           helix::platform::current_key());
        return;
    }

    // Only a release from a manifest whose signature verified, with the hash that signature
    // vouches for, is downloaded. A release found through the GitHub fallback carries neither:
    // it can tell the user an update exists, never install it.
    if (!helix::release_is_verified(*cached_info_)) {
        const std::string version = cached_info_->version;
        lock.unlock();
        spdlog::error("[UpdateChecker] Download refused: v{} did not come from a signed manifest",
                      version);
        report_download_status(DownloadStatus::Error, 0, lv_tr("Error: Update can't be verified"),
                               "The release list's signature could not be verified");
        TelemetryManager::instance().record_update_failure("unsigned_manifest", version,
                                                           helix::platform::current_key());
        return;
    }

    // Already busy AND the modal is showing it — a double tap on Install.
    // Leave the in-progress screen alone. Verifying belongs here too: the
    // worker is mid-SHA256 and equally not restartable.
    auto current = download_status_.load();
    if (current == DownloadStatus::Downloading || current == DownloadStatus::Verifying ||
        current == DownloadStatus::Installing) {
        spdlog::warn("[UpdateChecker] Download already in progress");
        return;
    }

    lock.unlock();

    // NEVER join the previous worker here. This runs on the LVGL thread from a
    // button's event callback, and the worker can be parked inside the
    // SYNCHRONOUS helix::tls::trusted_download(), whose req->timeout is 3600 seconds
    // and which only a TransferCancel ends early. A join therefore freezes the
    // touchscreen for up to an hour with no repaint.
    //
    // The status enum checked above cannot answer "is a worker alive":
    // cancel_download() only sets a flag, and the worker cannot act on it
    // before trusted_download() returns, while
    // UpdatesSettingsOverlay::hide_update_download_modal() resets the status to
    // Idle the instant the user taps Cancel. An Install, Cancel, Install
    // sequence passes that enum guard, so only the worker's own `active` below
    // refuses it.
    if (download_in_flight()) {
        spdlog::warn("[UpdateChecker] Previous download worker still running — refusing re-entry "
                     "(cancel is deferred; libhv cannot be interrupted)");
        report_download_status(DownloadStatus::Error, 0,
                               lv_tr("Error: Previous download still finishing"),
                               "A previous download is still finishing. Wait a few seconds "
                               "and try again.");
        return;
    }

    // The worker has returned, so this join is immediate.
    if (download_thread_.joinable()) {
        download_thread_.join();
    }

    report_download_status(DownloadStatus::Downloading, 0, lv_tr("Starting download..."));

    // Wrap — pthread_create EAGAIN under thread exhaustion throws
    // std::system_error; if this is invoked from a UI event-cb frame the
    // throw aborts via std::terminate ([L083]).
    // The worker's state exists before its thread, and `active` is true from
    // the start: it is what every later caller uses to tell "a worker exists"
    // from "the status enum says something", and setting it inside the thread
    // body would leave a window where neither is true. The worker takes the
    // release and the lifetime token with it, on this thread, and from then on
    // reads neither the cached release nor the lifetime guard.
    auto worker = make_download_worker();
    download_worker_ = worker;
    try {
        download_thread_ = helix::make_thread([this, worker, origin]() {
            // Clears on every exit path, including a throw out of do_download()
            // (which would terminate anyway, but leaving the flag set would
            // wedge every future attempt behind the re-entry guard). It goes
            // through the worker's own copy, never through the checker: by the
            // time this runs, the checker may be gone.
            DownloadWorker::ActiveGuard guard{worker};
            do_download(*this, origin, *worker);
        });
    } catch (const std::system_error& e) {
        worker->active.store(false);
        spdlog::error("[UpdateChecker] Failed to spawn download thread: {}", e.what());
        report_download_status(DownloadStatus::Error, 0, lv_tr("System busy — try again"));
    }
}

void UpdateChecker::cancel_download() {
    if (download_worker_) {
        download_worker_->cancelled.store(true);
        if (download_worker_->transfer_cancel)
            download_worker_->transfer_cancel->cancel();
    }
    // Deferred, not immediate. The transfer ends within about a second of the
    // cancel, and the worker observes the flag only then. download_in_flight()
    // stays true until then and start_download() refuses re-entry on it: the
    // caller resets download_status_ to Idle before the worker is gone.
    if (download_in_flight()) {
        spdlog::info("[UpdateChecker] Download cancel requested — the worker stops when the "
                     "current transfer ends");
    }
}

void UpdateChecker::reap_download_thread(std::chrono::milliseconds wait) {
    if (!download_thread_.joinable()) {
        return;
    }
    DownloadWorker& worker = *download_worker_;
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (worker.active.load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            // Give up and detach. The worker is inside the synchronous
            // trusted_download() (req->timeout = 3600s),
            // so joining would hang shutdown, and on the destructor path
            // process exit, for up to an hour. This is the same escape hatch
            // HttpExecutor::stop() takes, for the same reason.
            //
            // Safe before the install: from its next check the worker reads
            // only its own state, and the queue drops the reports it queued,
            // because shutdown() and the destructor move the generation its
            // token carries before they return. A worker already inside
            // do_install() goes on from its own copy of the install plan.
            //
            // Not a violation of the "no detach for one-shot work" rule: that
            // rule is about SPAWNING detached (pthread_create EAGAIN then
            // std::terminate, #724/#837). The thread already exists here.
            worker.abandoned.store(true);
            download_thread_.detach();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    download_thread_.join();
}

void UpdateChecker::report_from_worker(UpdateChecker* checker, const DownloadWorker& worker,
                                       DownloadStatus status, int progress, const std::string& text,
                                       const std::string& error) {
    // defer() drops the callback here, and again when the queue applies it,
    // once the generation has moved on.
    worker.lifetime.defer("UpdateChecker::worker_status",
                          [checker, status, progress, text, error]() {
                              checker->report_download_status(status, progress, text, error);
                          });
}

void UpdateChecker::report_download_failure(UpdateChecker* checker, const DownloadWorker& worker,
                                            const char* telemetry_kind, const std::string& text,
                                            const std::string& error, int http_code,
                                            int64_t file_size, int64_t exit_code,
                                            const std::string& telemetry_error, int telemetry_code,
                                            const std::string& telemetry_host) {
    worker.lifetime.defer(
        "UpdateChecker::download_failed",
        [checker, kind = std::string(telemetry_kind), version = worker.version, text, error,
         http_code, file_size, exit_code, telemetry_error, telemetry_code, telemetry_host]() {
            checker->report_download_status(DownloadStatus::Error, 0, text, error);
            TelemetryManager::UpdateFailureDetail detail;
            detail.transfer_error = telemetry_error;
            detail.transfer_code = telemetry_code;
            detail.host = telemetry_host;
            TelemetryManager::instance().record_update_failure(
                kind, version, helix::platform::current_key(), http_code, file_size, exit_code,
                detail);
        });
}

void UpdateChecker::report_download(UpdateChecker* checker, DownloadWorker* worker,
                                    DownloadStatus status, int progress, const std::string& text,
                                    const std::string& error) {
    if (worker) {
        report_from_worker(checker, *worker, status, progress, text, error);
    } else {
        checker->report_download_status(status, progress, text, error);
    }
}

void UpdateChecker::queue_on_main(DownloadWorker* worker, const char* tag,
                                  helix::ui::UpdateCallback fn) {
    if (worker) {
        worker->lifetime.defer(tag, std::move(fn));
        return;
    }
    helix::ui::queue_update(tag, std::move(fn)); // QUEUE_TAG_OK: callers pass literals
}

void UpdateChecker::do_download(UpdateChecker& checker, InstallOrigin origin,
                                DownloadWorker& worker) {
    // From here to do_install() the worker reads its own state and static
    // functions only. Once a reap marks it abandoned it stops at its next
    // check, and every report it makes is queued through its token, so neither
    // needs the checker to exist.
    if (worker.abandoned.load() || worker.url.empty()) {
        return;
    }
    const std::string& url = worker.url;

    // Installing a zip release needs *some* way to read a zip. `unzip` is the
    // usual one, but the K2's OpenWrt firmware ships no unzip binary and no
    // BusyBox unzip applet — only python3, which can do the job. Fail solely
    // when neither exists, rather than demanding unzip specifically.
    if (path_is_zip(url) && available_zip_tool(worker.plan.environment) == ZipTool::None) {
        spdlog::error("[UpdateChecker] Neither `unzip` nor a python3 with zipfile+zlib is "
                      "available — cannot install zip releases on this system");
        report_download_failure(&checker, worker, "missing_unzip",
                                lv_tr("Error: `unzip` not installed"),
                                "Install unzip (or a python3 with zlib), then retry the update");
        return;
    }

    DownloadPathDiag diag;
    auto download_path = get_download_path(worker.plan.environment, &diag,
                                           required_download_space_bytes(worker.download_bytes));
    if (download_path.empty()) {
        // Build an actionable subtitle that names the dir we tried and the
        // shortfall, so users can see *where* to free up space rather than
        // staring at a generic message.
        const auto need_mb = diag.threshold_bytes / (1024 * 1024);
        std::string detail;
        if (diag.best_dir.empty()) {
            detail = fmt::format("No writable directory found. Need {} MB free.", need_mb);
        } else {
            const auto have_mb = static_cast<double>(diag.best_free_bytes) / (1024.0 * 1024.0);
            detail = fmt::format("Need {} MB free; {} has {:.0f} MB. Free up disk space and retry.",
                                 need_mb, diag.best_dir, have_mb);
        }
        report_download_failure(&checker, worker, "no_disk_space",
                                lv_tr("Error: Not enough disk space"), detail);
        return;
    }

    // Rewrite the staged filename to match the URL's archive format. The
    // extraction path (extract_installer_from_tarball) dispatches on extension,
    // so a .zip URL must land in a .zip file — not the legacy .tar.gz name.
    if (path_is_zip(url)) {
        auto slash = download_path.find_last_of('/');
        std::string dir = (slash == std::string::npos) ? "" : download_path.substr(0, slash + 1);
        download_path = dir + kDownloadFilenameZip;
    }

    // Never start the transfer on a worker the checker has stopped waiting
    // for: the transfer can run for an hour.
    if (worker.abandoned.load()) {
        return;
    }

    spdlog::info("[UpdateChecker] Downloading {} to {}", url, download_path);

    // Progress callback, called on this thread by trusted_download(). It reads
    // only the worker's throttle and queues each report through the token, so
    // a worker that was abandoned or cancelled queues nothing.
    auto progress_cb = [&checker, &worker](size_t received, size_t total) {
        if (worker.abandoned.load() || worker.cancelled.load())
            return;

        int percent = 0;
        if (total > 0) {
            percent = static_cast<int>((100 * received) / total);
        }

        // Throttle UI updates to every 2%
        if (percent - worker.progress_shown >= 2 || percent == 100) {
            worker.progress_shown = percent;
            auto mb_received = static_cast<double>(received) / (1024.0 * 1024.0);
            auto mb_total = static_cast<double>(total) / (1024.0 * 1024.0);
            auto text =
                fmt::format(lv_tr("Downloading... {:.1f}/{:.1f} MB"), mb_received, mb_total);
            report_from_worker(&checker, worker, DownloadStatus::Downloading, percent, text);
        }
    };

    helix::tls::TransferFailure transfer;
    // The primary and its mirror share one CA store load.
    const helix::tls::TrustSession trust;
    const size_t result = helix::download_first_available(
        {url, worker.mirror_url},
        [&](const std::string& source) {
            if (source != url) {
                spdlog::warn("[UpdateChecker] Download from {} failed ({}); trying {}", url,
                             helix::tls::failure_kind_name(transfer.kind), source);
                worker.progress_shown = 0;
            }
            transfer = {};
            return helix::tls::trusted_download(source, download_path, progress_cb, &transfer,
                                                worker.transfer_cancel.get());
        },
        [&worker] { return worker.abandoned.load() || worker.cancelled.load(); });

    if (worker.abandoned.load()) {
        // reap_download_thread() may have detached this thread and the
        // checker may be gone. Clean up the file and touch nothing of it.
        std::remove(download_path.c_str());
        return;
    }

    if (worker.cancelled.load()) {
        spdlog::info("[UpdateChecker] Download cancelled");
        std::remove(download_path.c_str());
        report_from_worker(&checker, worker, DownloadStatus::Idle, 0, "");
        return;
    }

    if (result == 0) {
        const char* kind = helix::tls::failure_kind_name(transfer.kind);
        spdlog::error("[UpdateChecker] Download failed from {}: {} (code {}, HTTP {}, host {})",
                      url, *kind ? kind : "unknown", transfer.code, transfer.http_status,
                      transfer.host);
        std::remove(download_path.c_str()); // Clean up partial download
        report_download_failure(&checker, worker, "download_failed",
                                lv_tr("Error: Download failed"), "Failed to download update file",
                                transfer.http_status, -1, -1, kind, transfer.code,
                                telemetry_release_host(transfer.host));
        return;
    }

    if (result < 1024 * 1024) {
        spdlog::error("[UpdateChecker] Downloaded file too small: {} bytes", result);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "file_too_small",
                                lv_tr("Error: Invalid download"), "Downloaded file is too small",
                                -1, static_cast<int64_t>(result));
        return;
    }
    if (result > 150 * 1024 * 1024) {
        spdlog::error("[UpdateChecker] Downloaded file too large: {} bytes", result);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "file_too_large",
                                lv_tr("Error: Invalid download"), "Downloaded file is too large",
                                -1, static_cast<int64_t>(result));
        return;
    }

    spdlog::info("[UpdateChecker] Download complete: {} bytes", result);
    report_from_worker(&checker, worker, DownloadStatus::Verifying, 100,
                       lv_tr("Verifying download..."));

    // Verify archive integrity (fork/exec to avoid shell injection)
    bool corrupt = false;
    if (path_is_zip(download_path)) {
        switch (verify_zip_integrity(download_path, worker.plan.environment)) {
        case ZipIntegrity::Ok:
            break;
        case ZipIntegrity::Corrupt:
            corrupt = true;
            break;
        case ZipIntegrity::Unverifiable:
            // Nothing on this system can test the archive. Don't fail the
            // update on a missing tool — the SHA256 check below is the real
            // integrity gate whenever the manifest supplies a hash.
            spdlog::warn("[UpdateChecker] No tool available to test zip integrity; "
                         "relying on SHA256 verification");
            break;
        }
    } else {
        corrupt = UpdateChecker::safe_exec({resolve_tool("gunzip"), "-t", download_path},
                                           worker.plan.environment) != 0;
    }
    // Testing the archive took long enough for a reap to give up waiting.
    // From here the worker checks after every slow step, before it logs or
    // reports: at process exit the loggers are gone while a detached worker
    // still runs.
    if (worker.abandoned.load()) {
        std::remove(download_path.c_str());
        return;
    }
    if (corrupt) {
        spdlog::error("[UpdateChecker] Archive verification failed");
        std::remove(download_path.c_str());
        report_download_failure(
            &checker, worker, "corrupt_download", lv_tr("Error: Corrupt download"),
            "Downloaded file failed integrity check", -1, static_cast<int64_t>(result));
        return;
    }

    spdlog::info("[UpdateChecker] Archive verified OK");

    const bool right_architecture =
        validate_elf_architecture(download_path, worker.plan.environment);
    if (worker.abandoned.load()) {
        std::remove(download_path.c_str());
        return;
    }
    if (!right_architecture) {
        spdlog::error("[UpdateChecker] Downloaded update is for wrong architecture!");
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "wrong_architecture",
                                lv_tr("Error: Wrong architecture"),
                                "Downloaded binary doesn't match this device's architecture");
        return;
    }

    // Verify the SHA-256 the signed manifest gave for this download
    if (worker.sha256.empty()) {
        spdlog::error("[UpdateChecker] No SHA256 hash for {}, refusing to install", download_path);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "sha256_missing",
                                lv_tr("Error: Verification failed"),
                                "No checksum to verify the download against");
        return;
    }
    report_from_worker(&checker, worker, DownloadStatus::Verifying, 100,
                       lv_tr("Verifying SHA256 checksum..."));
    const auto actual_sha256 = helix::compute_file_sha256(download_path);
    // Hashing takes seconds on a small board, so this is where a reap's wait
    // most often runs out.
    if (worker.abandoned.load()) {
        std::remove(download_path.c_str());
        return;
    }

    if (actual_sha256.empty()) {
        spdlog::error("[UpdateChecker] Failed to compute SHA256 of {}", download_path);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "sha256_compute_failed",
                                lv_tr("Error: Verification failed"),
                                "Could not compute checksum of downloaded file");
        return;
    }

    if (actual_sha256 != worker.sha256) {
        spdlog::error("[UpdateChecker] SHA256 mismatch! expected={} actual={}", worker.sha256,
                      actual_sha256);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "sha256_mismatch",
                                lv_tr("Error: Checksum mismatch"),
                                "Downloaded file does not match expected checksum");
        return;
    }

    spdlog::info("[UpdateChecker] SHA256 verified OK: {}", actual_sha256);

    // do_install() refuses a worker whose download was cancelled, which is
    // every worker a reap abandoned: shutdown() and the destructor set
    // `cancelled` before they wait.
    do_install(&checker, worker.plan, download_path, origin, &worker);
}

UpdateChecker::ZipTool UpdateChecker::available_zip_tool(const ChildEnvironment& env) {
    if (!find_tool_path("unzip").empty()) {
        return ZipTool::Unzip;
    }
    // No unzip binary (K2's OpenWrt firmware). python3 can read zips itself,
    // but only with zipfile AND zlib — release archives are deflated.
    const std::string py_bin = find_tool_path("python3");
    if (!py_bin.empty() &&
        UpdateChecker::safe_exec({py_bin, "-c", "import zipfile, zlib"}, env) == 0) {
        return ZipTool::Python;
    }
    return ZipTool::None;
}

namespace {

/// Force the owner-exec bit on an extracted installer or binary. do_install()
/// runs the extracted install.sh via execv(), which fails with EACCES if the
/// archive stored the member without mode bits — so neither extraction path may
/// rely on the zip carrying them.
void ensure_member_executable(const std::string& extract_dir, const std::string& member) {
    const bool is_script = member.size() >= 3 && member.compare(member.size() - 3, 3, ".sh") == 0;
    const bool in_bin = member.rfind("bin/", 0) == 0 || member.find("/bin/") != std::string::npos;
    if (!is_script && !in_bin) {
        return;
    }
    const std::string path = extract_dir + "/" + member;
    struct stat st {};
    if (stat(path.c_str(), &st) == 0) {
        chmod(path.c_str(), st.st_mode | S_IXUSR);
    }
}

} // namespace

int UpdateChecker::extract_zip_member(const std::string& zip_path, const std::string& extract_dir,
                                      const std::string& member, const ChildEnvironment& env) {
    // -q quiet, -o overwrite without prompting (no TTY during in-app updates).
    const std::string unzip_bin = find_tool_path("unzip");
    if (!unzip_bin.empty()) {
        int ret = UpdateChecker::safe_exec(
            {unzip_bin, "-q", "-o", zip_path, member, "-d", extract_dir}, env);
        if (ret == 0) {
            ensure_member_executable(extract_dir, member);
        }
        return ret;
    }

    const std::string py_bin = find_tool_path("python3");
    if (!py_bin.empty()) {
        return UpdateChecker::safe_exec(
            {py_bin, "-c", kPyExtractScript, zip_path, member, extract_dir}, env);
    }

    spdlog::error("[UpdateChecker] No unzip binary and no python3 — cannot extract '{}'", member);
    return -1;
}

UpdateChecker::ZipIntegrity UpdateChecker::verify_zip_integrity(const std::string& zip_path,
                                                                const ChildEnvironment& env) {
    // python3's zipfile does a real per-entry CRC test. Prefer it over
    // `unzip -t`, which is either rejected outright or a silent no-op on the
    // BusyBox builds we ship to (see the header comment for the specifics).
    const std::string py_bin = find_tool_path("python3");
    if (!py_bin.empty()) {
        // Exit codes: 0 = intact, 1 = corrupt, 2 = this python cannot test zips.
        // Code 2 matters on the AD5M, whose python3.7 is built without zlib:
        // ZipFile() raises "Compression requires the (missing) zlib module" for
        // a deflated release zip, which must NOT be read as corruption.
        static constexpr const char* kTestScript =
            "import sys\n"
            "try:\n"
            "    import zipfile, zlib\n"
            "except Exception:\n"
            "    sys.exit(2)\n"
            "try:\n"
            "    with zipfile.ZipFile(sys.argv[1]) as zf:\n"
            "        sys.exit(1 if zf.testzip() is not None else 0)\n"
            "except RuntimeError:\n"
            "    sys.exit(2)\n"
            "except Exception:\n"
            "    sys.exit(1)\n";
        int ret = UpdateChecker::safe_exec({py_bin, "-c", kTestScript, zip_path}, env);
        if (ret == 0) {
            return ZipIntegrity::Ok;
        }
        if (ret == 1) {
            return ZipIntegrity::Corrupt;
        }
        // ret == 2 (or a crashed interpreter): fall through to the unzip probe.
    }

    // No usable python zipfile. Fall back to `unzip -l`, which reads the central
    // directory on both BusyBox and info-zip: it catches truncation and garbage
    // without false-failing a valid archive the way `-t` does on BusyBox 1.31.
    const std::string unzip_bin = find_tool_path("unzip");
    if (!unzip_bin.empty()) {
        int ret = UpdateChecker::safe_exec({unzip_bin, "-l", zip_path}, env);
        return (ret == 0) ? ZipIntegrity::Ok : ZipIntegrity::Corrupt;
    }

    return ZipIntegrity::Unverifiable;
}

bool UpdateChecker::validate_elf_architecture(const std::string& tarball_path,
                                              const ChildEnvironment& env) {
    // Use the compile-time platform key to determine expected architecture.
    // uname().machine is unreliable: Pi4 with 64-bit kernel + 32-bit userspace
    // reports "aarch64" even though only 32-bit ARM binaries can execute.
    const std::string platform = helix::platform::current_key();
    spdlog::info("[UpdateChecker] Platform key: {}", platform);

    const helix::platform::Info* expected = helix::platform::find(platform);
    if (!expected || expected->elf_class == 0) {
        spdlog::info("[UpdateChecker] Platform '{}' — skipping ELF validation", platform);
        return true;
    }

    std::string temp_dir = tarball_path + ".validate";
    mkdir(temp_dir.c_str(), 0750);

    const std::string rm_bin = resolve_tool("rm");

    // Extract binary from archive for inspection — member path differs by
    // format (see extract_installer_from_tarball comment).
    const bool is_zip = path_is_zip(tarball_path);
    const std::string binary_member =
        is_zip ? std::string("bin/helix-screen") : std::string("helixscreen/bin/helix-screen");

    int ret;
    if (is_zip) {
        ret = extract_zip_member(tarball_path, temp_dir, binary_member, env);
    } else {
        ret = extract_tar_member(tarball_path, temp_dir, binary_member, env);
    }
    if (ret != 0) {
        spdlog::warn("[UpdateChecker] Could not extract binary for validation, skipping");
        UpdateChecker::safe_exec({rm_bin, "-rf", temp_dir}, env);
        return true;
    }

    const std::string binary_path =
        is_zip ? (temp_dir + "/bin/helix-screen") : (temp_dir + "/helixscreen/bin/helix-screen");

    FILE* f = fopen(binary_path.c_str(), "rb");
    if (!f) {
        spdlog::warn("[UpdateChecker] Could not open extracted binary for validation");
        UpdateChecker::safe_exec({rm_bin, "-rf", temp_dir}, env);
        return true;
    }

    uint8_t header[20];
    size_t nread = fread(header, 1, sizeof(header), f);
    fclose(f);

    UpdateChecker::safe_exec({rm_bin, "-rf", temp_dir}, env);

    if (nread < 20) {
        spdlog::error("[UpdateChecker] Binary too small to be valid ELF ({} bytes)", nread);
        return false;
    }

    if (!helix::platform::elf_header_matches(*expected, header)) {
        spdlog::error(
            "[UpdateChecker] Architecture mismatch! Runtime is {} (class={}, data={}, "
            "machine=0x{:x}) but binary has class={}, data={}, machine bytes {:02x}{:02x}",
            platform, expected->elf_class, expected->elf_data, expected->elf_machine, header[4],
            header[5], header[18], header[19]);
        return false;
    }

    spdlog::info("[UpdateChecker] Architecture validation passed ({})", platform);
    return true;
}

UpdateChecker::InstallPlan UpdateChecker::make_install_plan(const std::string& version) const {
    // Every field here belongs to the main thread, which is the only caller.
    InstallPlan plan(install_state_);
    plan.version = version;
    plan.install_root_override = install_root_override_;
    plan.install_log_override = install_log_override_;
    plan.environment = ChildEnvironment::snapshot();
    plan.rollback_dir = helix::update::rollback_dir();
    plan.rollback_supported = helix::update::auto_rollback_supported();
    plan.supervised = plan.environment.get("INVOCATION_ID") != nullptr ||
                      plan.environment.get("HELIX_SUPERVISED") != nullptr;
    plan.timeout = install_timeout_;
    plan.poll_interval = install_poll_interval_;
    plan.complete_hold_ms = complete_hold_ms_;
    plan.restart_hold_ms = restart_hold_ms_;
    plan.restart_marshal_timeout_ms = restart_marshal_timeout_ms_;
    plan.stop_after_arm_for_test = stop_after_arm_for_test_;
    plan.machine_busy_hook = machine_busy_hook_;
    return plan;
}

std::string UpdateChecker::cached_version_locked() const {
    return cached_info_ ? cached_info_->version : kUncachedVersion;
}

UpdateChecker::InstallPlan UpdateChecker::make_install_plan() const {
    std::string version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        version = cached_version_locked();
    }
    return make_install_plan(version);
}

std::shared_ptr<UpdateChecker::DownloadWorker> UpdateChecker::make_download_worker() {
    // Main thread only, before the worker's thread exists: everything the
    // worker reads from then on is copied here.
    std::lock_guard<std::mutex> lock(mutex_);
    InstallPlan plan = make_install_plan(cached_version_locked());
    auto worker = std::make_shared<DownloadWorker>(async_lifetime_.token(), std::move(plan));
    worker->transfer_cancel = std::make_shared<helix::tls::TransferCancel>();
    if (cached_info_) {
        worker->url = cached_info_->download_url;
        worker->mirror_url = helix::release_mirror_url(
            cached_info_->download_url, effective_r2_base_url(), cached_info_->tag_name);
        worker->version = cached_info_->version;
        worker->sha256 = cached_info_->sha256;
        worker->download_bytes = cached_info_->download_bytes;
    }
    return worker;
}

void UpdateChecker::do_install(UpdateChecker* checker, const InstallPlan& plan,
                               const std::string& tarball_path, InstallOrigin origin,
                               DownloadWorker* worker) {
    // On the download worker every report is queued for the main thread
    // through the worker's token; on the main thread it is written at once.
    const auto report = [checker, worker](DownloadStatus status, int progress,
                                          const std::string& text,
                                          const std::string& error = std::string()) {
        report_download(checker, worker, status, progress, text, error);
    };

    const std::string& version = plan.version;
    // The app's environment as the main thread saw it when it planned this install.
    const ChildEnvironment& env = plan.environment;

    if (worker && worker->cancelled.load()) {
        flog_info("[UpdateChecker] do_install() cancelled, aborting");
        std::remove(tarball_path.c_str());
        report(DownloadStatus::Idle, 0, "");
        return;
    }
    flog_info("[UpdateChecker] do_install() ENTER: tarball={}", tarball_path);

    // install.sh stops, reloads and restarts systemd units with the host's own
    // systemctl, and on a dev machine every one of those asks polkit.
    if (auto* rc = get_runtime_config(); rc && rc->test_mode) {
        flog_warn("[UpdateChecker] TEST MODE: not running the installer for {} on this host",
                  version);
        std::remove(tarball_path.c_str());
        report(DownloadStatus::Error, 0, lv_tr("Error: This install can't update itself"),
               "Test mode never runs the installer");
        return;
    }

    report(DownloadStatus::Installing, 100, "");

    // Resolve install root BEFORE install.sh runs: the installer then replaces
    // the tree this binary was started from, and app_get_install_root() finds
    // the tree through that binary. The path is needed to chdir() after
    // install.sh finishes (see below).
    const std::string install_root =
        plan.install_root_override.empty() ? app_get_install_root() : plan.install_root_override;

    // Safety net: copy config to fallback dir BEFORE calling install.sh.
    // The installer keeps its own settings backup in its TMP_DIR, which it
    // removes when it finishes. These backups supplement the rolling backups in
    // /var/lib/helixscreen/ maintained by Config::save(). Config::init()
    // auto-restores from either location.
    //
    // Prefer HELIX_CONFIG_DIR when set (Yocto-packaged baselines, where settings
    // live outside the RO install tree) — otherwise fall back to install_root.
    {
        if (!install_root.empty()) {
            std::string config_src_dir = install_root + "/config";
            if (const char* env_dir = env.get("HELIX_CONFIG_DIR");
                env_dir != nullptr && env_dir[0] != '\0') {
                config_src_dir = env_dir;
            }
            std::string config_src = config_src_dir + "/settings.json";
            std::string env_src = config_src_dir + "/helixscreen.env";
            const std::string cp_bin = resolve_tool("cp");
            const std::string mkdir_bin = resolve_tool("mkdir");
            const std::string config_bak = config_backup_fallback();
            const std::string env_bak = env_backup_fallback();

            std::string fallback_dir = app_constants::update::backup_fallback_dir();
            UpdateChecker::safe_exec({mkdir_bin, "-p", fallback_dir}, env);

            struct stat st {};
            if (stat(config_src.c_str(), &st) == 0) {
                int ret = UpdateChecker::safe_exec({cp_bin, "-f", config_src, config_bak}, env);
                if (ret == 0) {
                    flog_info("[UpdateChecker] Pre-update config backup: {}", config_bak);
                } else {
                    flog_warn("[UpdateChecker] Failed to create pre-update config backup (exit {})",
                              ret);
                }
            }
            if (stat(env_src.c_str(), &st) == 0) {
                int ret = UpdateChecker::safe_exec({cp_bin, "-f", env_src, env_bak}, env);
                if (ret == 0) {
                    flog_info("[UpdateChecker] Pre-update env backup: {}", env_bak);
                } else {
                    flog_warn("[UpdateChecker] Failed to create pre-update env backup (exit {})",
                              ret);
                }
            }
        } else {
            flog_warn("[UpdateChecker] Could not resolve install root for pre-update backup");
        }
    }

    // Extract install.sh from the NEW tarball so we always run the version-matched
    // installer. This prevents failures when the local install.sh is outdated and
    // missing functions that the new version's main() calls.
    std::string install_script;
    std::string extracted_dir = tarball_path + ".installer";
    bool extracted_from_tarball = false;

    flog_debug("[UpdateChecker] Creating extracted_dir: {}", extracted_dir);
    int mkdir_ret = mkdir(extracted_dir.c_str(), 0750);
    flog_debug("[UpdateChecker] mkdir returned {} (errno={})", mkdir_ret,
               mkdir_ret < 0 ? strerror(errno) : "ok");

    const std::string rm_bin = resolve_tool("rm");

    flog_debug("[UpdateChecker] Extracting installer from tarball...");
    install_script = extract_installer_from_tarball(tarball_path, extracted_dir, env);
    if (!install_script.empty()) {
        extracted_from_tarball = true;
        flog_info("[UpdateChecker] Using installer extracted from tarball: {}", install_script);
    } else {
        // Fall back to local install.sh (best effort for older tarballs without it)
        flog_warn(
            "[UpdateChecker] Could not extract install.sh from tarball, falling back to local");
        UpdateChecker::safe_exec({rm_bin, "-rf", extracted_dir}, env);
        install_script = find_local_installer();
        flog_info("[UpdateChecker] Local installer search result: '{}'", install_script);
    }

    if (install_script.empty()) {
        flog_error("[UpdateChecker] Cannot find install.sh");
        report(DownloadStatus::Error, 0, lv_tr("Error: Installer not found"),
               "Cannot locate install.sh script");
        TelemetryManager::instance().record_update_failure("installer_not_found", version,
                                                           helix::platform::current_key());
        return;
    }

    // Write installer output to a persistent log in /var/log/ so it survives
    // process restart and is available for post-update debugging.  Fall back
    // to the backup directory beside the config backups if /var/log/ isn't
    // writable: read-only rootfs, wedged tmpfs, etc.  See system/log_path_probe.h
    // for why a real-write probe is needed: open(O_CREAT|O_TRUNC) succeeds on a
    // full tmpfs and install.sh's first printf then dies silently under `set -e`
    // with a 0-byte log (the CC1 failure mode).
    //
    // Sizing the headroom: install.sh emits ~20-50 KB on the happy path and
    // up to ~500 KB on a cascading-error path.  On top of that the same
    // tmpfs typically hosts syslog, dropbear, wpa_supplicant, and install.sh's
    // own child processes, all writing during the install window.  5 MB is
    // ~10× the log's worst case and leaves enough room that "passed the
    // probe" means the FS is genuinely healthy, not marginal.
    constexpr uint64_t kMinInstallLogFreeBytes = 5 * 1024 * 1024; // 5 MB

    std::string install_log = plan.install_log_override.empty() ? "/var/log/helixscreen-install.log"
                                                                : plan.install_log_override;
    {
        auto probe = helix::system::probe_log_path_writable(install_log, kMinInstallLogFreeBytes);
        if (!probe.ok) {
            // Beside the backups, not beside the tarball: the tarball sits in the
            // install tree, which install.sh's swap moves away mid-install.
            const std::string fallback =
                app_constants::update::backup_fallback_dir() + "/helixscreen-install.log";
            flog_warn("[UpdateChecker] {} not writable ({}), falling back to {}", install_log,
                      probe.error, fallback);
            install_log = fallback;
            probe = helix::system::probe_log_path_writable(install_log, kMinInstallLogFreeBytes);
            if (!probe.ok) {
                flog_error("[UpdateChecker] fallback log {} also not writable ({}); "
                           "install.sh stdout/stderr will be lost",
                           install_log, probe.error);
            }
        }
    }

    flog_info("[UpdateChecker] Running: {} --local {} --update", install_script, tarball_path);
    flog_info("[UpdateChecker] install_script access(X_OK)={} tarball access(R_OK)={}",
              access(install_script.c_str(), X_OK), access(tarball_path.c_str(), R_OK));
    flog_info("[UpdateChecker] install_log={}", install_log);
    {
        char cwd_buf[PATH_MAX] = {};
        const char* cwd = getcwd(cwd_buf, sizeof(cwd_buf));
        flog_info("[UpdateChecker] cwd={} uid={} euid={} pid={}", cwd ? cwd : "(error)", getuid(),
                  geteuid(), getpid());
    }
    {
        struct stat st {};
        if (stat(tarball_path.c_str(), &st) == 0) {
            flog_info("[UpdateChecker] tarball size: {} bytes", st.st_size);
        } else {
            flog_error("[UpdateChecker] stat({}) failed: {}", tarball_path, strerror(errno));
        }
    }

    // Hand our already-probed staging dir to install.sh via TMP_DIR, so it
    // uses the directory this process picked instead of running its own
    // detect_tmp_dir probe. compute_update_staging_dir() guarantees a
    // dot-prefixed dir OUTSIDE the install root, never under INSTALL_DIR,
    // which the installer's --update flow rm -rf's (dotfile loop) and mv's
    // (atomic swap). Only hand it off when its parent is actually writable;
    // otherwise leave TMP_DIR unset and let install.sh's own detect_tmp_dir
    // probe take over. Computed and logged on the parent side because logging
    // may not flush from the child after fork().
    const std::string staging_dir = compute_update_staging_dir(tarball_path, install_root);
    const std::string staging_parent = helix::paths::dirname(staging_dir);
    const bool staging_writable = helix::paths::is_writable_dir(staging_parent);
    if (staging_writable) {
        flog_info("[UpdateChecker] Handing staging dir to installer: TMP_DIR={}", staging_dir);
    } else {
        flog_info("[UpdateChecker] Staging parent {} not writable; leaving TMP_DIR unset for "
                  "installer to probe",
                  staging_parent);
    }

    // A manual install during an automatic install's trial ends that trial: the
    // guard would otherwise restore the trial's predecessor over this install.
    const std::string& rollback_guard_dir = plan.rollback_dir;
    if (origin == InstallOrigin::User && helix::update::rollback_guard_armed(rollback_guard_dir)) {
        flog_info("[UpdateChecker] Manual install: ending the automatic update's rollback trial");
        helix::update::disarm_rollback_guard(rollback_guard_dir);
    }

    // An automatic install keeps the previous version beside the new one for the
    // launcher's rollback guard; install.sh refuses an update that cannot.
    const bool keep_previous = helix::update::keep_previous_for_install(
        origin == InstallOrigin::Automatic, plan.rollback_supported, !rollback_guard_dir.empty());
    // A print started from a slicer while the download ran owns the machine now.
    if (origin == InstallOrigin::Automatic && machine_busy(plan.machine_busy_hook)) {
        flog_info("[UpdateChecker] Automatic install of {} skipped: a job holds the machine",
                  version);
        std::remove(tarball_path.c_str());
        report(DownloadStatus::Idle, 0, "");
        queue_on_main(worker, "UpdateChecker::auto_install_retry",
                      [checker] { checker->auto_install_attempted_version_.clear(); });
        return;
    }

    std::string previous_file;
    std::string swapped_file;
    if (keep_previous) {
        previous_file = rollback_guard_dir + "/" + helix::update::kRollbackPreviousFile;
        swapped_file = rollback_guard_dir + "/" + helix::update::kRollbackSwappedFile;
        std::remove(previous_file.c_str());
        std::remove(swapped_file.c_str());
        flog_info("[UpdateChecker] Automatic install: keeping the previous version ({})",
                  previous_file);
    }

    // Fork install.sh with its output redirected to a persistent log file.
    // Using a file instead of a pipe means we get the full output even if this
    // process is killed by systemd's stop_service during the install step.
    int ret = -1;
    bool timed_out = false;
    std::vector<std::string> install_lines; // install.sh output, for the UI's failure detail
    bool installer_may_run = false;         // waitpid failed: the child may still be running
    // install.sh's swap changes release_info.json, which helixscreen-update.path
    // watches; without the sentinel that unit restarts the service under a
    // running install.sh, before this process can finish the update.
    plan.state->installing.store(true);
    write_self_restart_sentinel();
    {
        int log_fd = open(install_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0640);
        if (log_fd < 0) {
            flog_error("[UpdateChecker] Could not open install log {}: {}", install_log,
                       strerror(errno));
        } else {
            flog_info("[UpdateChecker] Install log fd={}", log_fd);
        }

        // Built before the fork: the child of this threaded process may not
        // allocate or call setenv().
        ChildEnvironment installer_env = env;
        // The installer re-detects the host, and a host only this build knows it
        // runs on (Arch Linux ARM on a tablet) looks unsupported to it. It takes
        // this key when its own detection finds nothing.
        installer_env.set("HELIX_APP_PLATFORM", helix::platform::current_key());
        // An in-app self-update: install.sh skips stop_service/start_service on
        // SysV, and the watchdog handles the restart.
        installer_env.set("HELIX_SELF_UPDATE", "1");
        if (keep_previous) {
            installer_env.set("HELIX_UPDATE_KEEP_PREVIOUS", "1");
            installer_env.set("HELIX_UPDATE_PREVIOUS_FILE", previous_file);
            installer_env.set("HELIX_UPDATE_SWAPPED_FILE", swapped_file);
        }
        if (staging_writable) {
            installer_env.set("TMP_DIR", staging_dir);
        }
        const char* argv[] = {install_script.c_str(), "--local", tarball_path.c_str(), "--update",
                              nullptr};
        // Without a log, install.sh writes where the app's own output goes.
        ChildIo io;
        io.stdout_fd = log_fd >= 0 ? log_fd : STDOUT_FILENO;
        io.stderr_fd = log_fd >= 0 ? log_fd : STDERR_FILENO;
        // A session of its own, so SIGTERM to the app's process group misses it.
        // That does NOT escape the systemd cgroup, so install.sh must not rely on
        // surviving a `systemctl stop helixscreen` mid-install. On a self-update
        // the installer stops and starts nothing itself: the restart is this
        // app's own _exit(0).
        ChildOptions options;
        options.new_session = true;
        const pid_t pid =
            spawn_child(install_script.c_str(), argv, installer_env.envp(), io, options);
        if (pid < 0) {
            flog_error("[UpdateChecker] Could not start install.sh: {}", strerror(errno));
            if (log_fd >= 0)
                close(log_fd);
        } else {
            // Naming the installer keeps the sentinel through a Moonraker
            // reconnect or an app restart while install.sh still runs.
            write_self_restart_sentinel(static_cast<int>(pid));
            flog_info("[UpdateChecker] Forked install.sh as pid={}, waiting...", pid);
            if (log_fd >= 0)
                close(log_fd);

            const int timeout_seconds = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(plan.timeout).count());
            constexpr auto kTermGrace = std::chrono::milliseconds(500);

            static constexpr const char* install_message_keys[] = {
                "Still working...", "Almost there...", "Just a bit more...",
                "Hang tight...",    "Finishing up...",
            };
            constexpr int num_messages =
                sizeof(install_message_keys) / sizeof(install_message_keys[0]);

            const auto start = std::chrono::steady_clock::now();
            const auto elapsed_seconds = [start] {
                return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                                            std::chrono::steady_clock::now() - start)
                                            .count());
            };
            int last_reported = 0;
            const ChildWaitResult wait =
                terminate_and_reap(pid, start + plan.timeout, kTermGrace, plan.poll_interval, [&] {
                    const int elapsed = elapsed_seconds();
                    if (elapsed >= last_reported + 10 && elapsed < timeout_seconds) {
                        last_reported = elapsed - elapsed % 10;
                        flog_info("[UpdateChecker] Still waiting for install.sh pid={} ({}s/{}s)",
                                  pid, last_reported, timeout_seconds);
                        if (last_reported >= 30) {
                            int idx = ((last_reported - 30) / 10) % num_messages;
                            report(DownloadStatus::Installing, 100,
                                   lv_tr(install_message_keys[idx]));
                        }
                    }
                    return true;
                });

            switch (wait.outcome) {
            case ChildWaitOutcome::Exited: {
                const int status = wait.status;
                bool normal_exit = WIFEXITED(status);
                bool signaled = WIFSIGNALED(status);
                ret = wait.exit_code();
                int sig = signaled ? WTERMSIG(status) : 0;
                flog_info("[UpdateChecker] install.sh (pid={}) exited after ~{}s", pid,
                          elapsed_seconds());
                flog_info(
                    "[UpdateChecker] install.sh exit: code={} normal={} signaled={} signal={}", ret,
                    normal_exit, signaled, sig);
                break;
            }
            case ChildWaitOutcome::TimedOut:
            case ChildWaitOutcome::Cancelled:
                timed_out = true;
                flog_error("[UpdateChecker] install.sh timed out after {}s, {}", timeout_seconds,
                           wait.killed ? "killed" : "terminated");
                // install.sh is reaped, but what it started (subshells, a hung
                // child) is not. setsid() made it the leader of its own group, and
                // the id stays reserved while any member lives.
                ::kill(-pid, SIGKILL);
                break;
            case ChildWaitOutcome::WaitFailed:
                flog_error("[UpdateChecker] waitpid(install) failed: {} (errno={})",
                           strerror(wait.wait_errno), wait.wait_errno);
                installer_may_run = true;
                break;
            }
        }

        // Read install log: emit it to spdlog, and keep its lines so a failed
        // install can show the cause in the UI (the user can't see the log file
        // from the touchscreen).
        {
            struct stat log_stat {};
            if (stat(install_log.c_str(), &log_stat) == 0) {
                flog_info("[UpdateChecker] Install log exists: {} bytes", log_stat.st_size);
            } else {
                flog_error("[UpdateChecker] Install log MISSING {}: {}", install_log,
                           strerror(errno));
            }
        }
        FILE* lf = fopen(install_log.c_str(), "r");
        if (lf) {
            char line[512];
            int line_count = 0;
            flog_info("[UpdateChecker] ---- install.sh output ----");
            while (fgets(line, sizeof(line), lf)) {
                size_t len = strlen(line);
                while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                    line[--len] = '\0';
                }
                spdlog::info("[install.sh] {}", line);
                line_count++;
                install_lines.emplace_back(line);
            }
            flog_info("[UpdateChecker] ---- end install.sh output ({} lines) ----", line_count);
            fclose(lf);
        } else {
            flog_error("[UpdateChecker] Could not read install log {}: {}", install_log,
                       strerror(errno));
        }
        // install_log keeps what install.sh printed: step, warning and error
        // lines. The installer's full log is printer_data/logs/
        // helixscreen-install.log, or logs/ under its state root.
    }

    flog_info("[UpdateChecker] Cleaning up: tarball={} extracted={} (from_tarball={})",
              tarball_path, extracted_dir, extracted_from_tarball);
    std::remove(tarball_path.c_str());
    if (extracted_from_tarball) {
        UpdateChecker::safe_exec({rm_bin, "-rf", extracted_dir}, env);
    }

    // An automatic install whose swap already made the new tree live is not
    // undone here: the launcher's guard judges it, as it would a clean install.
    const bool swapped_then_failed =
        helix::update::decide_after_install(
            ret == 0, keep_previous,
            keep_previous && !installer_may_run &&
                helix::update::install_swapped_tree(rollback_guard_dir)) ==
        helix::update::AfterInstall::RestartGuarded;
    settle_self_restart_sentinel(ret == 0 || installer_may_run || swapped_then_failed);
    if (ret != 0 && !swapped_then_failed) {
        plan.state->installing.store(false);
    }
    if (ret != 0 && !swapped_then_failed) {
        flog_error("[UpdateChecker] Install script failed with code {}", ret);
        std::string ui_text =
            timed_out ? lv_tr("Installation timed out") : lv_tr("Installation failed");
        const std::string detail = install_failure_detail(install_lines);
        if (!detail.empty()) {
            ui_text += "\n" + detail;
        }
        report(DownloadStatus::Error, 0, ui_text,
               "install.sh returned error code " + std::to_string(ret));
        std::string reason = timed_out ? "install_timeout" : "install_failed";
        TelemetryManager::UpdateFailureDetail telemetry_detail;
        telemetry_detail.install_detail =
            install_failure_telemetry_detail(install_lines, device_identifiers(env));
        TelemetryManager::instance().record_update_failure(
            reason, version, helix::platform::current_key(), -1, -1, ret, telemetry_detail);
        return;
    }

    if (swapped_then_failed) {
        spdlog::warn("[UpdateChecker] install.sh failed (code {}) after the swap; restarting into "
                     "v{} under the rollback guard",
                     ret, version);
        TelemetryManager::UpdateFailureDetail telemetry_detail;
        telemetry_detail.install_detail =
            install_failure_telemetry_detail(install_lines, device_identifiers(env));
        TelemetryManager::instance().record_update_failure(
            timed_out ? "install_timeout_after_swap" : "install_failed_after_swap", version,
            helix::platform::current_key(), -1, -1, ret, telemetry_detail);
    } else {
        spdlog::info("[UpdateChecker] Update installed successfully!");
    }

    if (keep_previous) {
        arm_rollback_guard(rollback_guard_dir, install_root, version,
                           swapped_then_failed ? helix::update::kRollbackSwappedFile
                                               : helix::update::kRollbackPreviousFile);
    }
    // Restore CWD after install.sh moved/deleted the old install directory.
    // The init script does `cd $DAEMON_DIR` before launching, so our CWD was
    // inside the install dir.  install.sh does:
    //   mv /opt/helixscreen /opt/helixscreen.old
    //   mv new_install /opt/helixscreen
    //   rm -rf /opt/helixscreen.old
    // After the rm, our CWD inode is deleted and any relative path operation
    // (e.g. telemetry writes to "config/") triggers SIGABRT on some platforms.
    // install_root was resolved via /proc/self/exe BEFORE the swap; now it
    // points to the new install directory at the same path.
    if (!install_root.empty()) {
        if (chdir(install_root.c_str()) == 0) {
            spdlog::info("[UpdateChecker] Restored CWD to {}", install_root);
        } else {
            spdlog::warn("[UpdateChecker] chdir({}) failed: {}", install_root, strerror(errno));
        }
    }

    // After the chdir: a relative config path must resolve in the new install.
    if (origin == InstallOrigin::Automatic) {
        queue_on_main(worker, "UpdateChecker::remember_auto_installed",
                      [checker, version] { checker->remember_auto_installed(version); });
    }

    if (plan.stop_after_arm_for_test) {
        return;
    }

    // Write update success flag for telemetry (picked up on next boot)
    TelemetryManager::write_update_success_flag("config", version, HELIX_VERSION,
                                                helix::platform::current_key());

    // Write restart marker so watchdog knows this exit is expected.
    // Safety net: even if _exit(0) below doesn't execute (e.g., SIGABRT from
    // stale CWD), the watchdog sees the marker and skips the crash dialog.
    {
        std::string marker = app_constants::update::update_restart_marker_path();
        std::ofstream ofs(marker);
        if (ofs) {
            spdlog::info("[UpdateChecker] Wrote update restart marker: {}", marker);
        } else {
            spdlog::warn("[UpdateChecker] Failed to write update restart marker: {}", marker);
        }
    }

    // Write sentinel so helixscreen-update.service (triggered by release_info.json
    // change) knows the watchdog is already handling the restart.  Without this,
    // both the watchdog and the path-watcher race to restart, causing a double-start.
    // The sentinel is NOT deleted by the update service — the path watcher can fire
    // multiple times after an atomic swap.  Cleaned up on next successful startup.
    //
    // Written beside the install (survives PrivateTmp, read by update.service).
    // Also write legacy /tmp sentinel for backward compat with old service files.
    write_self_restart_sentinel();
    // The installing flag stays set: the process exits right after the status hold, and a
    // reconnect during the hold must keep this pid-less sentinel.
    {
        // Legacy location (may not work with PrivateTmp=true)
        std::ofstream ofs_legacy(app_constants::update::legacy_self_restart_sentinel());
    }

    finish_install_and_restart(checker, plan, install_root, worker);
}

void UpdateChecker::remember_auto_installed(const std::string& version) {
    auto* config = Config::get_instance();
    config->set<std::string>(kAutoInstalledVersionKey, version);
    config->save();
}

void UpdateChecker::finish_install_and_restart(UpdateChecker* checker, const InstallPlan& plan,
                                               const std::string& install_root,
                                               DownloadWorker* worker) {
    // Runs on the download worker.
    //
    // Each report is queued for the main thread, so ::_exit(0) immediately
    // after one of them means it never reaches the screen: the last frame the
    // user ever saw was "Installing... Do not power off your printer." while
    // the process was already gone. Hold between the reports so the LVGL
    // thread can render each, then hand the exit to that thread, the same
    // reason handle_update_response() queues handle_external_update_complete()
    // instead of calling it from the WebSocket callback.
    const std::string& version = plan.version;
    const auto report = [checker, worker](DownloadStatus status, int progress,
                                          const std::string& text) {
        report_download(checker, worker, status, progress, text, "");
    };
    report(DownloadStatus::Complete, 100,
           fmt::format(lv_tr("v{} installed! Restarting..."), version));
    std::this_thread::sleep_for(std::chrono::milliseconds(plan.complete_hold_ms));

    // Restarting (7): update_download_modal.xml renders this state and
    // documents the 2s/1s transition into it.
    report(DownloadStatus::Restarting, 100, "");
    std::this_thread::sleep_for(std::chrono::milliseconds(plan.restart_hold_ms));

    // The latch is reached through the shared state, not the checker: at
    // process exit the checker may be gone while this worker still runs.
    const auto state = plan.state;
    const bool supervised = plan.supervised;
    helix::ui::queue_update("UpdateChecker::restart_after_install",
                            [state, install_root, supervised]() {
                                perform_update_restart(*state, install_root, supervised);
                            });

    // Backstop: nothing may leave a half-installed process running just because
    // the main loop is gone (headless run, shutdown already underway). If the
    // marshalled call has not fired by the deadline, restart from here instead.
    // perform_update_restart() is once-only, so at most one of the two forks.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(plan.restart_marshal_timeout_ms);
    while (!state->restart_initiated.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    perform_update_restart(*state, install_root, supervised);
}

void UpdateChecker::perform_update_restart(InstallState& state, const std::string& install_root,
                                           bool supervised) {
    if (state.restart_initiated.exchange(true)) {
        return;
    }
    if (state.restart_action) {
        state.restart_action();
        return;
    }

    // Restart strategy depends on whether we're supervised.
    // _exit(0) is used in all cases to avoid racing with destructors on other
    // threads — the binary on disk has been replaced and normal shutdown may
    // touch stale resources.

    if (!supervised) {
        // No watchdog/systemd — fork+exec the new binary before exiting,
        // otherwise _exit(0) just kills the process with nothing to restart it.
        // Use the filesystem path (not /proc/self/exe) because install.sh has
        // replaced the binary at this path — /proc/self/exe still points to
        // the old (deleted) inode.
        char** argv = app_get_stored_argv();
        std::string bin_path = install_root + "/bin/helix-screen";

        spdlog::info("[UpdateChecker] Not supervised — fork+exec restart: {}", bin_path);
        spdlog::default_logger()->flush();

        pid_t pid = fork();
        if (pid < 0) {
            spdlog::error("[UpdateChecker] Fork failed: {} — falling back to _exit(0)",
                          strerror(errno));
            spdlog::default_logger()->flush();
        } else if (pid == 0) {
            // Child: brief delay for parent to exit, then exec new binary
            usleep(200000); // 200ms
            execv(bin_path.c_str(), argv);
            // execv failed — nothing we can do
            ::_exit(127);
        }
    }

    spdlog::info("[UpdateChecker] Restarting to apply update (supervised={})", supervised);
    spdlog::default_logger()->flush();
    ::_exit(0);
}

// Done with flush-on-write macros — only needed in do_install()
#undef flog_info
#undef flog_warn
#undef flog_error
#undef flog_debug
#undef FLOG

// External update detection (Moonraker notify_update_response)

bool UpdateChecker::is_deployed_layout(const std::string& install_root) {
    return helix::install_provenance::is_install_tree(install_root);
}

bool UpdateChecker::startup_runs_restore(const char* service_restarts,
                                         const std::string& install_root, bool printers_install) {
    // Firmware that supervises HelixScreen owns its install root and config (#2154).
    if (helix::firmware_supervised()) {
        return false;
    }
    const bool service_runs_it = service_restarts != nullptr && service_restarts[0] != '\0';
    return !service_runs_it && printers_install && is_deployed_layout(install_root);
}

int UpdateChecker::run_restore_user_config(const std::string& install_root,
                                           std::chrono::milliseconds deadline) {
    const std::string script = install_root + "/config/restore-user-config.sh";
    struct stat st {};
    if (install_root.empty() || stat(script.c_str(), &st) != 0) {
        spdlog::warn("[UpdateChecker] No {} to relink the user config before the restart", script);
        return -1;
    }

    spdlog::info("[UpdateChecker] Relinking the user config: {}", script);
    spdlog::default_logger()->flush();
    const auto start = std::chrono::steady_clock::now();

    // argv is built before fork(): the child of a threaded process may make
    // only async-signal-safe calls, so no allocation there.
    std::string sh = "/bin/sh";
    std::string arg = script;
    char* argv[] = {sh.data(), arg.data(), nullptr};
    pid_t pid = fork();
    if (pid < 0) {
        spdlog::warn("[UpdateChecker] fork() for {} failed: {}", script, strerror(errno));
        return -1;
    }
    if (pid == 0) {
        // Its own process group, so a timeout ends whatever the script started
        // too (cp, find, sync), not just the shell.
        setpgid(0, 0);
        execv(argv[0], argv);
        ::_exit(127);
    }
    setpgid(pid, pid); // both sides: whichever runs first wins the race

    constexpr auto kTermGrace = std::chrono::milliseconds(500);
    constexpr auto kPollInterval = std::chrono::milliseconds(20);
    const ChildWaitResult wait =
        terminate_and_reap(pid, start + deadline, kTermGrace, kPollInterval);
    if (wait.outcome == ChildWaitOutcome::TimedOut) {
        // The shell is reaped; the group id stays reserved while any member
        // lives, so this reaches only what the script left running.
        kill(-pid, SIGKILL);
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    if (wait.outcome != ChildWaitOutcome::Exited) {
        spdlog::warn("[UpdateChecker] {} did not finish within {} ms; starting without it", script,
                     deadline.count());
        return -1;
    }
    const int code = wait.exit_code();
    if (code == 0) {
        spdlog::info("[UpdateChecker] User config relinked in {} ms", elapsed_ms);
    } else {
        spdlog::warn("[UpdateChecker] {} exited {} after {} ms; starting anyway", script, code,
                     elapsed_ms);
    }
    return code;
}

void UpdateChecker::handle_external_update_complete() {
    spdlog::info("[UpdateChecker] Moonraker completed external update of HelixScreen — restarting");

    // Write sentinel so helixscreen-update.service (systemd path watcher) skips
    // its restart — we're handling it here.  Same sentinel as self-update path.
    write_self_restart_sentinel();
    { std::ofstream ofs_legacy(app_constants::update::legacy_self_restart_sentinel()); }

    // Write restart marker so watchdog knows this exit is expected
    {
        std::string marker = app_constants::update::update_restart_marker_path();
        std::ofstream ofs(marker);
        if (ofs) {
            spdlog::info("[UpdateChecker] Wrote update restart marker: {}", marker);
        } else {
            spdlog::warn("[UpdateChecker] Failed to write update restart marker: {}", marker);
        }
    }

    // Restart strategy: same as do_install() but simpler — Moonraker already
    // replaced the binary on disk, we just need to restart the process.
    bool supervised = getenv("INVOCATION_ID") || getenv("HELIX_SUPERVISED");

    if (!supervised) {
        // No watchdog/systemd — fork+exec the new binary before exiting.
        // app_get_install_root() works from the executable path stored at
        // startup, so the binary Moonraker replaced does not change its answer.
        char** argv = app_get_stored_argv();
        std::string install_root = app_get_install_root();
        std::string bin_path = install_root.empty() ? "" : install_root + "/bin/helix-screen";

        if (!bin_path.empty() && argv) {
            spdlog::info("[UpdateChecker] Not supervised — fork+exec restart: {}", bin_path);
            spdlog::default_logger()->flush();

            pid_t pid = fork();
            if (pid < 0) {
                spdlog::error("[UpdateChecker] Fork failed: {} — falling back to _exit(0)",
                              strerror(errno));
                spdlog::default_logger()->flush();
            } else if (pid == 0) {
                usleep(200000); // 200ms for parent to exit
                execv(bin_path.c_str(), argv);
                ::_exit(127);
            }
        }
    }

    spdlog::info("[UpdateChecker] Restarting to apply external update (supervised={})", supervised);
    spdlog::default_logger()->flush();
    ::_exit(0);
}

// Static helpers

std::vector<std::string>
UpdateChecker::self_restart_sentinel_dirs(const std::string& install_root) {
    std::vector<std::string> dirs;
    const auto slash = install_root.find_last_of('/');
    if (!install_root.empty() && slash != std::string::npos) {
        dirs.push_back(install_root.substr(0, slash) + "/.helixscreen");
    }
    const std::string fallback = app_constants::update::backup_fallback_dir();
    if (dirs.empty() || dirs.front() != fallback) {
        dirs.push_back(fallback);
    }
    return dirs;
}

namespace {
std::vector<std::string> self_restart_sentinels() {
    const std::string& override_root = helix::update::detail::sentinel_install_root_ref();
    std::vector<std::string> paths;
    for (const auto& dir : UpdateChecker::self_restart_sentinel_dirs(
             override_root.empty() ? app_get_install_root() : override_root)) {
        paths.push_back(dir + "/self_restart_sentinel");
    }
    return paths;
}
} // namespace

bool UpdateChecker::write_self_restart_sentinel(int installer_pid) {
    bool wrote = false;
    for (const auto& sentinel : self_restart_sentinels()) {
        const std::string dir = std::filesystem::path(sentinel).parent_path().string();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            spdlog::warn("[UpdateChecker] Failed to create {}: {}", dir, ec.message());
        }
        std::ofstream ofs(sentinel, std::ios::trunc);
        if (!ofs) {
            spdlog::warn("[UpdateChecker] Failed to write sentinel: {}", sentinel);
            continue;
        }
        if (installer_pid > 0) {
            ofs << installer_pid << "\n";
        }
        spdlog::info("[UpdateChecker] Wrote self-restart sentinel: {}", sentinel);
        wrote = true;
    }
    return wrote;
}

bool UpdateChecker::sentinel_installer_running() {
    for (const auto& sentinel : self_restart_sentinels()) {
        std::ifstream in(sentinel);
        long pid = 0;
        if (!(in >> pid) || pid <= 0) {
            continue; // no file, or written without an installer (a restart is underway)
        }
        // A live pid is only the installer while it still runs install.sh: a
        // reused pid belongs to something else.
        std::ifstream cmdline("/proc/" + std::to_string(pid) + "/cmdline");
        std::string args((std::istreambuf_iterator<char>(cmdline)),
                         std::istreambuf_iterator<char>());
        if (args.find("install.sh") != std::string::npos) {
            return true;
        }
    }
    return false;
}

void UpdateChecker::settle_self_restart_sentinel(bool installed) {
    if (installed) {
        return;
    }
    // Nothing was installed, so no restart follows: a sentinel left behind would
    // make helixscreen-update.service skip the restart after a later Moonraker update.
    for (const auto& sentinel : self_restart_sentinels()) {
        std::error_code ec;
        std::filesystem::remove(sentinel, ec);
    }
}

std::string UpdateChecker::extract_installer_from_tarball(const std::string& tarball_path,
                                                          const std::string& extract_dir,
                                                          const ChildEnvironment& env) {
    // Member paths differ by archive format. The tar.gz has a top-level
    // helixscreen/ prefix ("helixscreen/install.sh") while the zip has a
    // FLAT layout ("install.sh") — that's the Moonraker Update Manager
    // contract, see mk/cross.mk release-* targets.
    const bool is_zip = path_is_zip(tarball_path);
    const std::string member =
        is_zip ? std::string(INSTALLER_FILENAME) : std::string("helixscreen/") + INSTALLER_FILENAME;

    int ext_ret;
    if (is_zip) {
        ext_ret = extract_zip_member(tarball_path, extract_dir, member, env);
    } else {
        ext_ret = extract_tar_member(tarball_path, extract_dir, member, env);
    }

    const std::string installer = is_zip ? (extract_dir + "/" + INSTALLER_FILENAME)
                                         : (extract_dir + "/helixscreen/" + INSTALLER_FILENAME);
    if (ext_ret == 0 && access(installer.c_str(), R_OK) == 0) {
        chmod(installer.c_str(), 0755);
        return installer;
    }

    return "";
}

std::string
UpdateChecker::find_local_installer(const std::vector<std::string>& extra_search_paths) {
    std::vector<std::string> search_paths;

    // Caller-supplied paths first (e.g., exe-relative)
    for (const auto& p : extra_search_paths) {
        search_paths.push_back(p);
    }

    // Resolve the install root through the canonical accessor,
    // app_get_install_root(): it accepts the /build/bin dev layout, and it
    // works from the executable path stored at startup, so a self-update does
    // not change its answer.
    const std::string install_root = app_get_install_root();
    if (!install_root.empty()) {
        search_paths.push_back(install_root + "/" + INSTALLER_FILENAME);
    }

    // Belt-and-suspenders: also derive the root directly from /proc/self/exe
    // (strip the binary name and a trailing /bin) WITHOUT the is_valid_data_root()
    // gate app_get_install_root() applies. This candidate ranks below the
    // canonical one, ahead of the well-known install roots, covering a partial
    // install whose root lacks ui_xml/ (rejected by the canonical resolver) but still has
    // install.sh. Deduped against the canonical candidate above.
    char exe_buf[PATH_MAX] = {};
    ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len > 0) {
        exe_buf[exe_len] = '\0';
        std::string exe_dir(exe_buf);
        auto slash = exe_dir.rfind('/');
        if (slash != std::string::npos) {
            exe_dir = exe_dir.substr(0, slash); // strip binary name → bin/
            if (exe_dir.size() >= 4 && exe_dir.substr(exe_dir.size() - 4) == "/bin") {
                std::string raw_root = exe_dir.substr(0, exe_dir.size() - 4);
                if (raw_root != install_root) {
                    search_paths.push_back(raw_root + "/" + INSTALLER_FILENAME);
                }
            }
        }
    }

    // Well-known install locations as fallback
    std::string fname = INSTALLER_FILENAME;
    for (const char* root : helix::kInstallRoots) {
        search_paths.push_back(std::string(root) + "/" + fname);
    }
    for (const char* root : helix::kHomeInstallRoots) {
        search_paths.push_back(std::string(root) + "/" + fname);
    }
    search_paths.push_back("build/installer/" + fname); // development fallback (make installer)

    for (const auto& path : search_paths) {
        if (access(path.c_str(), X_OK) == 0) {
            return path;
        }
    }

    return "";
}

// Public API

namespace {

// settings.json is web-writable, so the updater URLs it lists are ignored in
// favour of the root-owned state file; say so once per process for installs
// that still carry the keys.
void warn_legacy_update_url_keys(Config* config) {
    static bool warned = false;
    if (warned || config == nullptr) {
        return;
    }
    if (config->exists("/update/dev_url") || config->exists("/update/r2_url")) {
        warned = true;
        spdlog::warn("[UpdateChecker] ignoring /update/dev_url and /update/r2_url in settings.json"
                     " - set r2_url/dev_url in {} instead (owned by root, mode 0644)",
                     app_constants::update::state_dir() + "/update_urls.json");
    }
}

} // namespace

void UpdateChecker::check_for_updates(Callback callback) {
    if (shutting_down_) {
        spdlog::debug("[UpdateChecker] Ignoring check_for_updates during shutdown");
        return;
    }

    // Firmware-managed devices own updates externally, so looking is pointless
    // there. Everything else checks, INCLUDING a tree we cannot write: the check
    // is a manifest fetch and touches no files, and reporting the available
    // version is what lets a user on a non-updatable install know to re-run the
    // installer. start_download() is where applying is refused.
    if (update_checks_suppressed()) {
        spdlog::info("[UpdateChecker] Check skipped: updates are firmware-managed");
        return;
    }

    // Hold the mutex while reading and changing the check state. It is
    // released around the join below, because the worker thread's
    // report_result() takes the same mutex.
    std::unique_lock<std::mutex> lock(mutex_);

    if (status_ == Status::Checking) {
        spdlog::debug("[UpdateChecker] Check already in progress, ignoring");
        return;
    }

    // Rate limiting: return cached result if checked recently.
    // Skipped for dev channel (local server) — no risk of hammering remote APIs.
    auto now = std::chrono::steady_clock::now();
    auto time_since_last = now - last_check_time_;
    bool dev_channel = (get_channel() == UpdateChannel::Dev);

    if (!dev_channel && last_check_time_.time_since_epoch().count() > 0 &&
        time_since_last < kMinCheckInterval) {
        auto minutes_remaining =
            std::chrono::duration_cast<std::chrono::minutes>(kMinCheckInterval - time_since_last)
                .count();
        spdlog::debug("[UpdateChecker] Rate limited, {} minutes until next check allowed",
                      minutes_remaining);

        if (callback) {
            auto cached = cached_info_;
            auto status = status_.load();
            // Release lock before dispatching (callback may call back into UpdateChecker)
            lock.unlock();
            helix::ui::queue_update("UpdateChecker::check_for_updates",
                                    [callback, status, cached]() { callback(status, cached); });
        }
        return;
    }

    spdlog::info("[UpdateChecker] Starting update check");

    // CRITICAL: Join any previous thread before starting new one.
    // If a previous check completed naturally, the thread is still joinable
    // even though status is not Checking. Assigning to a joinable std::thread
    // causes std::terminate()!
    //
    // We must release the lock before joining to prevent deadlock - the worker
    // thread's report_result() also acquires this mutex.
    lock.unlock();
    if (worker_thread_.joinable()) {
        spdlog::debug("[UpdateChecker] Joining previous worker thread");
        worker_thread_.join();
    }
    lock.lock();

    // Re-check state after reacquiring lock (another thread may have started)
    if (status_ == Status::Checking || shutting_down_) {
        spdlog::debug("[UpdateChecker] State changed while joining, aborting");
        return;
    }

    pending_callback_ = callback;
    error_message_.clear();
    status_ = Status::Checking;
    cancelled_ = false;

    // Cache channel config on main thread (Config is NOT thread-safe)
    cached_channel_ = get_channel();
    auto* config = Config::get_instance();
    warn_legacy_update_url_keys(config);
    const auto update_urls = helix::config_trust::read_update_urls();
    cached_dev_url_ = update_urls.dev_url;
    // Keys named in update_urls.json replace every compiled-in key on every channel; naming
    // only one of the two leaves the other empty, so nothing verifies.
    if (update_urls.release_pubkey.empty() && update_urls.release_pq_pubkeys.empty()) {
        const auto& trusted = helix::release_signature::kTrustedKeys;
        cached_release_pubkey_ = std::string(trusted.release);
        cached_dev_pubkey_ = std::string(trusted.dev);
        cached_release_pq_pubkeys_ = std::string(trusted.release_pq);
        cached_dev_pq_pubkeys_ = std::string(trusted.dev_pq);
    } else {
        cached_release_pubkey_ = update_urls.release_pubkey;
        cached_release_pq_pubkeys_ = update_urls.release_pq_pubkeys;
        cached_dev_pubkey_.clear();
        cached_dev_pq_pubkeys_.clear();
        spdlog::warn("[UpdateChecker] release manifests are checked against the keys in "
                     "update_urls.json, not the release keys");
    }
    cached_r2_base_url_ = effective_r2_base_url();

    spdlog::debug("[UpdateChecker] check_for_updates: channel={} dev_url='{}' r2_base_url='{}'",
                  channel_name(cached_channel_),
                  cached_dev_url_.empty() ? "(none)" : cached_dev_url_, cached_r2_base_url_);

    // Update subjects on LVGL thread (check_for_updates is public, could be called from any thread)
    if (subjects_initialized_) {
        async_lifetime_.defer("UpdateChecker::check_for_updates", [this]() {
            lv_subject_set_int(&status_subject_, static_cast<int>(Status::Checking));
            shown_.status = Status::Checking;
            render_version_text();
        });
    }

    // Spawn worker thread. Wrap — pthread_create EAGAIN under thread
    // exhaustion throws std::system_error; would abort via std::terminate
    // if this is invoked from an event-cb frame ([L083]).
    try {
        worker_thread_ = helix::make_thread(&UpdateChecker::do_check, this);
    } catch (const std::system_error& e) {
        spdlog::error("[UpdateChecker] Failed to spawn check thread: {}", e.what());
        // Roll back state we set above so the next check_for_updates() call
        // can run, and notify the caller's callback with an Error result so
        // it doesn't hang waiting for a do_check() that never started.
        Callback cb_to_fire = std::move(pending_callback_);
        pending_callback_ = nullptr;
        status_ = Status::Error;
        error_message_ = "system busy";
        if (subjects_initialized_) {
            async_lifetime_.defer("UpdateChecker::check_for_updates_spawn_failed", [this]() {
                lv_subject_set_int(&status_subject_, static_cast<int>(Status::Error));
            });
        }
        if (cb_to_fire) {
            helix::ui::queue_update("UpdateChecker::check_for_updates",
                                    [cb_to_fire]() { cb_to_fire(Status::Error, std::nullopt); });
        }
    }
}

UpdateChecker::Status UpdateChecker::get_status() const {
    return status_.load();
}

std::optional<UpdateChecker::ReleaseInfo> UpdateChecker::get_cached_update() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cached_info_;
}

bool UpdateChecker::has_update_available() const {
    return status_ == Status::UpdateAvailable && get_cached_update().has_value();
}

std::string UpdateChecker::get_error_message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_message_;
}

void UpdateChecker::clear_cache() {
    std::lock_guard<std::mutex> lock(mutex_);
    cached_info_.reset();
    error_message_.clear();
    status_ = Status::Idle;
    spdlog::debug("[UpdateChecker] Cache cleared");
}

void UpdateChecker::on_channel_changed() {
    recheck_for_channel();
    sync_moonraker_channel();
}

void UpdateChecker::recheck_for_channel() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_info_.reset();
        error_message_.clear();
        status_ = Status::Idle;
        // Clearing the rate-limit clock is what makes the check below actually
        // go out. "Checked recently" only implies "the answer is still valid"
        // while the question is unchanged, and the channel IS the question.
        last_check_time_ = {};
    }

    // Off-thread readers (the debug bundle's update section) cannot consult
    // Config themselves; re-snapshot before the worker starts.
    refresh_config_snapshot();

    spdlog::info("[UpdateChecker] Update channel changed, re-checking");
    check_for_updates();
}

// Worker Thread

void UpdateChecker::do_check() {
    spdlog::debug("[UpdateChecker] Worker thread started");
    // Manifest, signature, GitHub fallback and changelog share one CA store load.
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
        if (ok && channel != UpdateChannel::Dev && !cancelled_) {
            add_changelog_notes(info);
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

// Channel setting and Moonraker's update entry

bool UpdateChecker::stanza_file_editable(const std::string& file, bool mod_host) {
    if (!mod_host)
        return true;
    const size_t slash = file.find_last_of('/');
    return (slash == std::string::npos ? file : file.substr(slash + 1)) == "user.moonraker.conf";
}

void UpdateChecker::sync_moonraker_channel() {
    sync_moonraker_channel_for(app_get_install_root());
}

namespace {

constexpr const char* kMoonrakerConf = "moonraker.conf";
constexpr const char* kHelixStanza = "update_manager helixscreen";
/// The only channel the stanza ever names (update_manager_web_channel in the installer).
constexpr const char* kStanzaChannel = "stable";
/// The stanza's name in machine.update.status's version_info.
constexpr const char* kHelixEntry = "helixscreen";

/// Both name the same directory once `.`, `..`, symlinks and trailing slashes are
/// resolved. Empty never matches: an unknown directory proves nothing.
bool same_directory(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty())
        return false;
    namespace fs = std::filesystem;
    std::error_code ec_a, ec_b;
    const fs::path pa = fs::weakly_canonical(helix::paths::strip_trailing_slash(a), ec_a);
    const fs::path pb = fs::weakly_canonical(helix::paths::strip_trailing_slash(b), ec_b);
    return !ec_a && !ec_b && pa == pb;
}

} // namespace

void UpdateChecker::defer_moonraker_sync_until_job_ends(const std::string& install_root) {
    moonraker_sync_root_ = install_root;
    if (moonraker_sync_after_job_)
        return;
    spdlog::info("[UpdateChecker] A job holds the machine; HelixScreen's Moonraker update entry "
                 "is synced when it ends");
    auto& print = get_printer_state().print_state();
    moonraker_sync_after_job_ = helix::ui::observe_print_lifecycle(
        print.get_print_lifecycle_subject(), this,
        [](UpdateChecker* self, PrintState state) {
            if (job_holds_machine(state))
                return;
            // Not from inside the observer that is being dropped.
            self->async_lifetime_.token().defer(
                "UpdateChecker::sync_moonraker_after_job", [self]() {
                    if (!self->moonraker_sync_after_job_)
                        return;
                    self->moonraker_sync_after_job_.reset();
                    spdlog::info("[UpdateChecker] The job ended; "
                                 "syncing the Moonraker update "
                                 "entry");
                    self->sync_moonraker_channel_for(self->moonraker_sync_root_);
                });
        },
        print.get_static_subjects_lifetime());
}

void UpdateChecker::sync_moonraker_channel_for(const std::string& install_root) {
    IMoonrakerAPI* api = get_moonraker_api();
    // Firmware that supervises HelixScreen owns moonraker.conf and decides whether
    // Moonraker's update manager tracks HelixScreen at all (#2154).
    if (!api || helix::firmware_supervised())
        return;
    // Whatever updates HelixScreen instead of the app (HELIX_DISABLE_AUTO_UPDATES: a
    // vendor's updater, as FLSUN_Updater is on the FLSUN T1) owns HelixScreen's entry in
    // Moonraker's update manager too, and may be the only way this install updates.
    if (externally_managed_ ? externally_managed_() : updates_externally_managed()) {
        spdlog::debug("[UpdateChecker] Updates are managed outside the app; leaving "
                      "Moonraker's HelixScreen update entry to whatever manages them");
        return;
    }
    moonraker_sync_root_ = install_root;

    // The stanza belongs to whichever HelixScreen the installer put on that machine.
    // A remote screen, or a second instance on another channel, would otherwise
    // impose its channel there, and two of them would restart Moonraker in turn.
    std::string host;
    uint16_t port = helix::kDefaultMoonrakerPort;
    if (!helix::diag::split_host_port(api->get_http_base_url(), host, port) ||
        !helix::is_moonraker_on_same_host(host)) {
        spdlog::debug("[UpdateChecker] Moonraker is not on this host; leaving its update "
                      "channel alone");
        return;
    }

    // Switching the entry needs a Moonraker restart, which drops Klipper's API
    // clients: nothing is written while a job holds the machine, and the sync
    // runs again when it ends.
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        defer_moonraker_sync_until_job_ends(install_root);
        return;
    }

    // Moonraker offers whatever differs from the running version, so on a prerelease
    // the newest stable release would show as an update that is really a downgrade.
    const auto running = helix::version::parse_version(running_version_);
    const bool want_listed =
        get_channel() == UpdateChannel::Stable && running && running->prerelease.empty();
    const bool mod_host = helix::firmware_mod_owns_moonraker_conf();
    // The newest sync wins, and detach() (every printer teardown) also bumps the
    // generation: a new API can reuse the old one's address, so the generation, not
    // the pointer, says this sync is still current.
    const uint64_t gen = ++moonraker_sync_generation_;
    // Taken here on the main thread; the transfer callbacks run on background threads.
    auto tok = async_lifetime_.token();

    // A superseded sync (a newer one, or detach() at printer teardown) stops
    // reading includes as well as writing.
    helix::system::ConfigDownloadFn download =
        helix::system::api_config_download(*api, [this, tok, gen]() {
            return !tok.expired() && gen == moonraker_sync_generation_.load();
        });

    // The stanza may sit in a file moonraker.conf pulls in with [include], as
    // mainsail.conf does on some firmware; it is rewritten where Moonraker reads it.
    helix::system::download_config_include_graph(
        *api, kMoonrakerConf, "",
        [this, tok, api, want_listed, mod_host, gen, install_root](
            const std::set<std::string>&, const std::map<std::string, std::string>& files) {
            using helix::MoonrakerConfigManager;
            // A listed stanza first; else one the installer switched off.
            std::string file =
                MoonrakerConfigManager::find_section_file(files, kMoonrakerConf, kHelixStanza);
            const bool listed = !file.empty();
            if (!listed) {
                for (const auto& [name, text] : files) {
                    if (MoonrakerConfigManager::has_switched_off_section(text, kHelixStanza)) {
                        file = name;
                        break;
                    }
                }
            }
            if (file.empty()) {
                // A "#~" header that is not a whole switched-off block was commented
                // or damaged by hand; it is left alone, as the installer leaves it.
                const std::string loose = std::string(MoonrakerConfigManager::kSwitchedOffPrefix) +
                                          "[" + kHelixStanza + "]";
                for (const auto& [name, text] : files) {
                    if (text.rfind(loose, 0) == 0 || text.find("\n" + loose) != std::string::npos) {
                        spdlog::warn("[UpdateChecker] {} has a commented-out [{}] HelixScreen did "
                                     "not write whole; leaving it alone. Delete or restore it and "
                                     "re-run the installer to list HelixScreen in Mainsail/Fluidd",
                                     name, kHelixStanza);
                    }
                }
                spdlog::debug("[UpdateChecker] No [{}] in moonraker.conf or its includes; "
                              "nothing to list or unlist",
                              kHelixStanza);
                return;
            }
            if (!stanza_file_editable(file, mod_host)) {
                spdlog::debug("[UpdateChecker] [{}] is in {}, which the firmware mod owns; "
                              "leaving it alone",
                              kHelixStanza, file);
                return;
            }
            const std::string& content = files.at(file);
            const std::string live =
                listed ? content : MoonrakerConfigManager::switch_section_on(content, kHelixStanza);
            // Moonraker expands a home reference with its own user's home, which is
            // this app's: the installer runs both as the Klipper user.
            const std::string path = helix::paths::expand_home(
                MoonrakerConfigManager::get_section_value(live, kHelixStanza, "path"),
                helix::paths::home());
            if (!same_directory(path, install_root)) {
                spdlog::debug("[UpdateChecker] {}'s helixscreen stanza is for '{}', not this "
                              "install ({}); leaving it alone",
                              file, path, install_root);
                return;
            }
            const std::string held = MoonrakerConfigManager::set_existing_value(
                live, kHelixStanza, "channel", kStanzaChannel);
            std::string updated = content; // already switched off on beta or dev
            if (want_listed) {
                updated = held;
            } else if (listed) {
                updated = MoonrakerConfigManager::switch_section_off(held, kHelixStanza);
            }
            // A restart can change what Moonraker lists only when this file is the one
            // copy of the stanza it reads; another copy (a mod's file, a second
            // include) wins whatever this one says, and restarting would loop.
            bool sole_copy = true;
            for (const auto& [name, text] : files) {
                if (name != file && MoonrakerConfigManager::has_section(text, kHelixStanza)) {
                    sole_copy = false;
                    break;
                }
            }
            // What a restart is made for: the file as it will stand and the state
            // wanted. Empty when a restart cannot help.
            const std::string restart_key =
                sole_copy ? file + '\n' + (want_listed ? "listed" : "off") + '\n' + updated
                          : std::string();
            if (updated == content) {
                // The file matches; Moonraker may still have the other state loaded
                // (a restart that was skipped, failed, or lost with an app restart).
                tok.defer("UpdateChecker::sync_moonraker_channel_loaded",
                          [this, api, gen, want_listed, restart_key]() {
                              if (gen == moonraker_sync_generation_.load())
                                  restart_moonraker_for_channel(*api, gen, want_listed,
                                                                restart_key);
                          });
                return;
            }
            const std::string want = want_listed ? "listed" : "switched off";
            tok.defer("UpdateChecker::sync_moonraker_channel", [this, tok, api, want, want_listed,
                                                                gen, file, updated, install_root,
                                                                restart_key]() {
                if (gen != moonraker_sync_generation_.load())
                    return;
                // The download took round-trips a print may have started in.
                if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
                    defer_moonraker_sync_until_job_ends(install_root);
                    return;
                }
                spdlog::info("[UpdateChecker] HelixScreen's Moonraker update entry in {}: {}", file,
                             want);
                api->transfers().upload_file(
                    "config", file, updated,
                    [this, tok, api, gen, want_listed, restart_key]() {
                        tok.defer("UpdateChecker::sync_moonraker_channel_restart",
                                  [this, api, gen, want_listed, restart_key]() {
                                      if (gen != moonraker_sync_generation_.load())
                                          return;
                                      restart_moonraker_for_channel(*api, gen, want_listed,
                                                                    restart_key);
                                  });
                    },
                    [file](const MoonrakerError& err) {
                        spdlog::warn("[UpdateChecker] Could not write {}: {}", file, err.message);
                    });
            });
        },
        [](const std::string& err) {
            // A newer sync, or detach(), superseding this one is routine.
            if (err.find(helix::system::kConfigDownloadNotWanted) != std::string::npos) {
                spdlog::debug("[UpdateChecker] Superseded channel sync stopped: {}", err);
                return;
            }
            spdlog::info("[UpdateChecker] Could not read moonraker.conf to sync the update "
                         "channel: {}",
                         err);
        },
        std::move(download));
}

bool UpdateChecker::moonraker_entry_matches(const json& status_result, bool want_listed) {
    const json* info = helix::json_util::find_member(status_result, "version_info");
    const json* entry =
        info && info->is_object() ? helix::json_util::find_member(*info, kHelixEntry) : nullptr;
    if (!entry)
        return !want_listed;
    if (!want_listed)
        return false;
    // A loaded entry following another channel is stale too; one that reports no
    // channel is taken as current.
    const std::string channel = helix::json_util::safe_string(*entry, "channel", kStanzaChannel);
    return channel == kStanzaChannel;
}

void UpdateChecker::restart_moonraker_for_channel(IMoonrakerAPI& api, uint64_t gen,
                                                  bool want_listed,
                                                  const std::string& restart_key) {
    // Restarting Moonraker drops Klipper's API clients mid-job. Checked again after
    // the status round-trip, during which a print can start; the sync then runs
    // again when the job ends.
    auto job_blocks_restart = [this]() {
        if (!job_holds_machine(get_printer_state().print_state().get_print_lifecycle()))
            return false;
        defer_moonraker_sync_until_job_ends(moonraker_sync_root_);
        return true;
    };
    if (job_blocks_restart())
        return;
    auto tok = async_lifetime_.token();
    // Moonraker's own view decides: it reads its config only at startup, so the
    // entry it has loaded, not the file, says whether a restart is needed. Every
    // path that skips one (busy, status unavailable, a failed restart, an app
    // restart in between) meets the same check at the next sync. Nor mid-update:
    // right after Moonraker updates this app, "Update All" may still be updating
    // Klipper or the OS. An unknown state counts as busy.
    IMoonrakerAPI* api_ptr = &api;
    api.get_client().send_jsonrpc(
        "machine.update.status", json::object(),
        [this, tok, api_ptr, gen, want_listed, restart_key,
         job_blocks_restart](const json& response) {
            const json* result = helix::json_util::find_member(response, "result");
            const bool busy = !result || helix::json_util::safe_bool(*result, "busy", /*def=*/true);
            const bool matches = result && moonraker_entry_matches(*result, want_listed);
            tok.defer(
                "UpdateChecker::restart_moonraker_for_channel",
                [this, api_ptr, gen, busy, matches, restart_key, job_blocks_restart]() {
                    if (gen != moonraker_sync_generation_.load() || job_blocks_restart())
                        return;
                    if (matches) {
                        spdlog::debug("[UpdateChecker] Moonraker's loaded update entry already "
                                      "matches; no restart");
                        return;
                    }
                    if (busy) {
                        spdlog::info("[UpdateChecker] Update entry takes effect at Moonraker's "
                                     "next restart (update_manager is busy)");
                        return;
                    }
                    // A restart that cannot change the outcome is never made, and one
                    // already made for this exact file and wish is not repeated: the
                    // mismatch is logged once and left.
                    if (restart_key.empty() || restart_key == moonraker_restarted_for_) {
                        const std::string seen = restart_key.empty() ? "\n" : restart_key;
                        if (moonraker_mismatch_logged_ != seen) {
                            moonraker_mismatch_logged_ = seen;
                            spdlog::warn("[UpdateChecker] Moonraker's update entry for "
                                         "HelixScreen disagrees with the app's channel, and {}; "
                                         "not restarting Moonraker for it",
                                         restart_key.empty()
                                             ? "another copy of the stanza decides it"
                                             : "a restart for this file already happened");
                        }
                        return;
                    }
                    moonraker_restarted_for_ = restart_key;
                    // The app's websocket drops with it and reconnects on its own; that
                    // rediscovery syncs again, finds Moonraker matching, and stops.
                    helix::publish_ui_request({helix::UiRequestKind::ExpectMoonrakerRestart});
                    api_ptr->restart_moonraker(
                        []() {
                            spdlog::info(
                                "[UpdateChecker] Restarting Moonraker to apply the update entry");
                        },
                        [](const MoonrakerError& err) {
                            spdlog::warn(
                                "[UpdateChecker] Moonraker restart for the update entry failed: {}",
                                err.message);
                        });
                });
        },
        [](const MoonrakerError& err) {
            spdlog::info("[UpdateChecker] Update entry takes effect at Moonraker's next "
                         "restart (update status unavailable: {})",
                         err.message);
        },
        0, /*silent=*/true);
}

UpdateChecker::UpdateChannel UpdateChecker::effective_channel(int stored) {
    switch (stored) {
    case 1:
        return UpdateChannel::Beta;
    case 2:
        return UpdateChannel::Dev;
    default:
        return UpdateChannel::Stable;
    }
}

UpdateChecker::UpdateChannel UpdateChecker::get_channel() const {
    if (!helix::platform_update_channels_supported()) {
        return UpdateChannel::Stable;
    }
    auto* config = Config::get_instance();
    return effective_channel(config->get<int>("/update/channel", 0));
}

const char* UpdateChecker::channel_name(UpdateChannel channel) {
    switch (channel) {
    case UpdateChannel::Beta:
        return "beta";
    case UpdateChannel::Dev:
        return "dev";
    case UpdateChannel::Stable:
        break;
    }
    return "stable";
}

void UpdateChecker::refresh_config_snapshot() {
    // Read Config on the caller's (main) thread, then publish under mutex_.
    ConfigSnapshot snap;
    snap.channel = channel_name(get_channel());
    snap.r2_base_url = effective_r2_base_url();

    std::lock_guard<std::mutex> lock(mutex_);
    config_snapshot_ = std::move(snap);
}

UpdateChecker::ConfigSnapshot UpdateChecker::config_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_snapshot_;
}

std::string UpdateChecker::effective_r2_base_url() {
    // Root-owned authority (state_dir/update_urls.json), never settings.json:
    // the updater downloads a payload and runs its install.sh from wherever
    // this points, and settings.json sits where the web UI can write it.
    std::string url = helix::config_trust::read_update_urls().r2_url;
    if (url.empty()) {
        url = kDefaultR2BaseUrl;
    }
    // Normalize: strip trailing slashes so callers can join with "/<path>".
    while (url.size() > 1 && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

// Dismissed Version

bool UpdateChecker::is_version_dismissed(const std::string& version) const {
    auto* config = Config::get_instance();

    auto dismissed_str = config->get<std::string>("/update/dismissed_version", "");
    if (dismissed_str.empty()) {
        return false;
    }

    auto dismissed = helix::version::parse_version(dismissed_str);
    auto check = helix::version::parse_version(version);

    if (!dismissed || !check) {
        return false;
    }

    // Dismissed if the version is <= the dismissed version
    // (i.e., only a NEWER version than what was dismissed should trigger notification)
    return *check <= *dismissed;
}

void UpdateChecker::dismiss_current_version() {
    std::string version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cached_info_) {
            version = cached_info_->version;
        }
    }

    if (version.empty()) {
        spdlog::warn("[UpdateChecker] dismiss_current_version called without cached update");
        return;
    }

    auto* config = Config::get_instance();

    config->set<std::string>("/update/dismissed_version", version);
    config->save();
    spdlog::info("[UpdateChecker] Dismissed version: {}", version);

    // Add history-only notification so user can find the update later
    std::string msg = fmt::format(lv_tr("v{} is available. Tap to update."), version);
    publish_history_entry(NoticeSeverity::INFO, lv_tr("Update Available"), msg,
                          "show_update_modal");
}

void UpdateChecker::report_rollback(const helix::update::RollbackResult& result) {
    spdlog::warn("[UpdateChecker] v{} did not start properly ({}); v{} was restored",
                 result.to_version, result.reason, result.from_version);

    auto* config = Config::get_instance();
    config->set<std::string>("/update/dismissed_version", result.to_version);
    config->save();

    TelemetryManager::UpdateFailureDetail detail;
    detail.install_detail = result.reason;
    TelemetryManager::instance().record_update_failure(
        "rollback", result.to_version, helix::platform::current_key(), -1, -1, -1, detail);

    config->set<std::string>(kRollbackNoticeKey, helix::update::format_rollback_notice(result));
    config->save();
}

void UpdateChecker::show_pending_rollback_notice() {
    auto* config = Config::get_instance();
    const auto notice =
        helix::update::parse_rollback_notice(config->get<std::string>(kRollbackNoticeKey, ""));
    if (!notice) {
        return;
    }
    const std::string msg = fmt::format(lv_tr("v{} did not start properly, so v{} was put back."),
                                        notice->to_version, notice->from_version);
    publish_notification(NoticeSeverity::WARNING, msg, lv_tr("Update Rolled Back"));

    // TIMER_DTOR_OK: one-shot, no owner, captures nothing; freed with LVGL
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t*) {
            auto* cfg = Config::get_instance();
            cfg->set<std::string>(kRollbackNoticeKey, "");
            cfg->save();
        },
        static_cast<uint32_t>(kRollbackNoticeSeconds) * 1000U, nullptr);
    lv_timer_set_repeat_count(timer, 1);
}

void UpdateChecker::arm_rollback_guard(const std::string& guard_dir,
                                       const std::string& install_root, const std::string& version,
                                       const char* previous_note) {
    std::string previous;
    if (!helix::update::read_rollback_file(guard_dir, previous_note, previous)) {
        spdlog::warn("[UpdateChecker] install.sh kept no previous version; no rollback armed");
        return;
    }
    helix::update::remove_rollback_file(guard_dir, helix::update::kRollbackPreviousFile);
    helix::update::remove_rollback_file(guard_dir, helix::update::kRollbackSwappedFile);

    helix::update::RollbackMarker marker;
    marker.install_dir = install_root;
    marker.previous_dir = helix::update::rollback_value(previous, "previous_dir");
    marker.from_version = HELIX_VERSION;
    marker.to_version = version;
    if (marker.install_dir.empty() || marker.previous_dir.empty()) {
        spdlog::warn("[UpdateChecker] Previous version path unknown; no rollback armed");
        return;
    }
    if (helix::update::write_rollback_file(guard_dir, helix::update::kRollbackArmedFile,
                                           helix::update::format_rollback_marker(marker))) {
        spdlog::info("[UpdateChecker] Rollback armed: v{} -> v{}, previous at {}",
                     marker.from_version, marker.to_version, marker.previous_dir);
        return;
    }
    // Nothing will restore it, and left in place it crowds the next update.
    helix::update::discard_kept_previous(marker.install_dir, marker.previous_dir);
}

bool UpdateChecker::machine_busy_on_main() {
    auto& print_state = get_printer_state().print_state();
    const bool klippy_ready =
        lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) ==
        static_cast<int>(KlippyState::READY);
    return job_holds_machine(print_state.get_print_lifecycle()) ||
           print_state.is_plr_snapshot_valid() || !klippy_ready;
}

bool UpdateChecker::machine_busy(const std::function<bool()>& hook) {
    if (hook) {
        return hook();
    }
    auto answer = std::make_shared<std::promise<bool>>();
    std::future<bool> result = answer->get_future();
    helix::ui::queue_update("UpdateChecker::machine_busy",
                            [answer]() { answer->set_value(machine_busy_on_main()); });
    // No answer from the main thread is not a clear "idle".
    if (result.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
        return true;
    }
    return result.get();
}

// Auto-Check Timer

namespace {
constexpr const char* kUpdateResponseMethod = "notify_update_response";
constexpr const char* kExternalUpdateHandler = "external_update_restart";

// notify_update_response params: [{"application":"helixscreen",
//   "proc_id":N, "message":"...", "complete":true/false}]
// Method callbacks always receive the full JSON-RPC message.
void handle_update_response(const json& msg) {
    const auto response = helix::fwupdate::parse_update_response(msg);
    if (!response || response->application != helix::fwupdate::kHelixScreenEntry)
        return;
    if (!response->complete) {
        spdlog::debug("[UpdateChecker] Moonraker updating helixscreen: {}", response->message);
        return;
    }
    // Defer to main thread — _exit(0) from a WebSocket callback
    // would skip flush and leave the display frozen.
    helix::ui::queue_update("update_checker::handle_update_response",
                            []() { UpdateChecker::handle_external_update_complete(); });
}
} // namespace

void helix::request_update_manager_refresh(helix::IMoonrakerClient& client,
                                           const std::string& name) {
    client.send_jsonrpc(
        "machine.update.refresh", json{{"name", name}},
        [name](const json&) {
            spdlog::info("[UpdateChecker] Moonraker refreshed its update status for {}", name);
        },
        [name](const MoonrakerError& err) {
            spdlog::debug("[UpdateChecker] Moonraker update refresh of {} declined: {}", name,
                          err.message);
        },
        0, /*silent=*/true);
}

void UpdateChecker::settle_sentinel_after_connect(helix::IMoonrakerClient& client) {
    namespace fs = std::filesystem;
    const std::vector<std::string> sentinels = self_restart_sentinels();
    if (install_state_->installing.load() || sentinel_installer_running()) {
        spdlog::info("[UpdateChecker] Keeping the self-restart sentinel: install.sh is running");
        return;
    }
    // helixscreen-update.service checks for the sentinel ten seconds after the
    // tree changes. A sentinel written moments ago (a rollback's restore) is
    // still answering that check, so it is removed once that has passed.
    for (const auto& sentinel : sentinels) {
        std::error_code ec;
        const auto written = fs::last_write_time(sentinel, ec);
        if (ec) {
            continue;
        }
        const auto age = fs::file_time_type::clock::now() - written;
        const auto fresh = std::chrono::seconds(kFreshSentinelSeconds);
        // A sentinel dated in the future survived a reboot onto a clock that is
        // behind (no RTC, no NTP yet): it is stale, not fresh.
        if (age >= decltype(age)::zero() && age < fresh) {
            const auto wait =
                std::chrono::duration_cast<std::chrono::milliseconds>(fresh - age).count() + 1000;
            spdlog::info("[UpdateChecker] Keeping the fresh self-restart sentinel for {} ms", wait);
            if (sentinel_cleanup_timer_ == nullptr && lv_is_initialized()) {
                sentinel_cleanup_timer_ = lv_timer_create(
                    [](lv_timer_t*) {
                        auto& self = UpdateChecker::instance();
                        self.sentinel_cleanup_timer_ = nullptr;
                        if (auto* c = get_moonraker_client()) {
                            self.settle_sentinel_after_connect(*c);
                        }
                    },
                    static_cast<uint32_t>(wait), nullptr);
                lv_timer_set_repeat_count(sentinel_cleanup_timer_, 1);
            }
            return;
        }
    }
    // The sentinel goes now, so a recheck still pending has nothing left to do.
    cancel_sentinel_cleanup_timer();
    bool removed = false;
    for (const auto& sentinel : sentinels) {
        std::error_code ec;
        removed = fs::remove(sentinel, ec) || removed;
    }
    if (removed) {
        spdlog::info("[UpdateChecker] Cleaned up self-restart sentinel");
        // Moonraker re-reads release_info.json only on a refresh, and its
        // own schedule can be a week apart, so Mainsail keeps showing the
        // version we just replaced. "helixscreen" is the update_manager
        // section the installer writes.
        helix::request_update_manager_refresh(client, "helixscreen");
    }
}

void UpdateChecker::on_connected(helix::IMoonrakerClient& client) {
    {
        settle_sentinel_after_connect(client);
        // Legacy: best-effort under PrivateTmp (sees private /tmp,
        // not real /tmp — stale real sentinels cleaned on reboot)
        std::error_code ec;
        std::filesystem::remove(app_constants::update::legacy_self_restart_sentinel(), ec);
    }

    // Detect when Moonraker finishes updating HelixScreen (e.g. via Mainsail).
    // On SysV platforms (AD5X, AD5M, K1) there is no systemd path watcher,
    // so this WebSocket-based detection is the only restart trigger.
    replace_method_callback(client, kUpdateResponseMethod, kExternalUpdateHandler,
                            handle_update_response);
}

void UpdateChecker::detach(helix::IMoonrakerClient& client) {
    ++moonraker_sync_generation_;
    // A sync waiting on this printer's job ends with it, as does what was
    // restarted or logged for this printer's Moonraker.
    moonraker_sync_after_job_.reset();
    moonraker_restarted_for_.clear();
    moonraker_mismatch_logged_.clear();
    // The recheck reconnects to whichever client is current; the next
    // on_connected schedules its own.
    cancel_sentinel_cleanup_timer();
    client.unregister_method_callback(kUpdateResponseMethod, kExternalUpdateHandler);
}

namespace {
constexpr uint32_t kAutoInstallTickMs = 5u * 60u * 1000u;
}

void UpdateChecker::start_auto_check() {
    // Firmware-managed devices own updates externally — nothing to schedule. A
    // non-writable install tree still auto-checks: the notification tells the user
    // a newer version exists, which on that layout is the only prompt they will
    // ever get to go re-run the installer.
    if (update_checks_suppressed()) {
        spdlog::info("[UpdateChecker] Auto-check disabled: updates are firmware-managed");
        return;
    }

    if (auto_check_timer_) {
        spdlog::debug("[UpdateChecker] Auto-check timer already running");
        return;
    }

    // A machine that can check but cannot install. Report it: in aggregate it shows as a cohort of
    // installs that never once fetched a manifest. Emitted here rather than from init()
    // (src/application/application_startup.cpp#init_process_services), because
    // TelemetryManager::init() runs after UpdateChecker::init(), and after the
    // auto_check_timer_ guard so a Moonraker reconnect does not re-send it.
    // Firmware-managed installs returned above and are not reported: that is a
    // deliberate configuration, not a fault.
    //
    // The context is a SHAPE, not a path. install_root embeds a username and
    // record_error()'s contract is pre-defined strings only; which of the two
    // writability terms was missing is the whole diagnostic value anyway.
    if (update_install_suppressed()) {
        const std::string root = app_get_install_root();
        const std::string parent = root.empty() ? std::string() : helix::paths::dirname(root);
        TelemetryManager::instance().record_error(
            "updates", "install_suppressed",
            fmt::format("parent_writable={},root_writable={},escalate={}",
                        !parent.empty() && helix::paths::probe_writable(parent) ? 1 : 0,
                        !root.empty() && helix::paths::probe_writable(root) ? 1 : 0,
                        root_escalation_available() ? 1 : 0));
        spdlog::warn("[UpdateChecker] Install is not self-updatable ({}); checking anyway so the "
                     "user can be told to re-run the installer",
                     install_suppression_reason());
    }

    spdlog::info("[UpdateChecker] Starting auto-check (15s initial delay, 24h periodic)");

    // 15s before the first check; the callback then makes it repeat every 24h.
    auto_check_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<UpdateChecker*>(lv_timer_get_user_data(timer));
            if (self->shutting_down_.load())
                return;

            spdlog::info("[UpdateChecker] Auto-check: performing initial check");
            // Printer firmware checks share this cadence rather than a timer of their own.
            helix::fwupdate::on_update_check_tick();

            self->check_for_updates([self](Status status, std::optional<ReleaseInfo> info) {
                if (status != Status::UpdateAvailable || !info) {
                    return;
                }

                // Never raise a downgrade unprompted. It is only actionable
                // because the user chose this channel; interrupting them with
                // "go back to an older build" is noise at best, and a transient
                // bad manifest would push it to the whole fleet at once.
                if (info->is_downgrade) {
                    spdlog::info("[UpdateChecker] Auto-check: {} is a downgrade, not notifying",
                                 info->version);
                    return;
                }

                if (SystemSettingsManager::instance().get_auto_update_mode() ==
                    static_cast<int>(helix::update::AutoUpdateMode::Off)) {
                    spdlog::info("[UpdateChecker] Auto-check: automatic updates are off, not "
                                 "notifying about {}",
                                 info->version);
                    return;
                }

                if (self->is_version_dismissed(info->version)) {
                    spdlog::info("[UpdateChecker] Auto-check: version {} is dismissed",
                                 info->version);
                    return;
                }

                // Skip while a job owns the machine, Preparing included.
                const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
                if (job_holds_machine(lifecycle)) {
                    spdlog::info("[UpdateChecker] Auto-check: skipping notification during print");
                    return;
                }

                // Guard against shutdown race (callback queued before shutdown)
                if (self->shutting_down_.load()) {
                    return;
                }

                if (self->subjects_initialized_) {
                    lv_subject_set_string(&self->release_notes_subject_,
                                          info->release_notes.c_str());
                    lv_subject_set_int(&self->changelog_visible_subject_, 0);
                }

                helix::publish_ui_request({helix::UiRequestKind::ShowUpdateNotification});
            });

            lv_timer_set_period(timer, 24u * 60u * 60u * 1000u);
            lv_timer_reset(timer);
        },
        15000, this);

    lv_timer_set_repeat_count(auto_check_timer_, -1); // infinite repeats

    // The overnight installer looks every few minutes so a window that opens while
    // someone is at the screen still installs once they leave. An install that
    // cannot update itself has nothing to schedule.
    if (update_install_suppressed()) {
        return;
    }
    auto_install_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<UpdateChecker*>(lv_timer_get_user_data(timer));
            if (self->shutting_down_.load())
                return;
            self->auto_update_tick(auto_update_now_from_system());
        },
        kAutoInstallTickMs, this);
    lv_timer_set_repeat_count(auto_install_timer_, -1);
}

void UpdateChecker::cancel_auto_check_timer() {
    // Neuter rather than delete: the timer's own callback runs inside
    // lv_timer_handler, where deleting a timer can corrupt the list (#750, #751).
    // lv_timer_cancel_safe() also no-ops once LVGL is gone, which is what makes
    // this callable from the destructor.
    if (auto_check_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(auto_check_timer_);
    }
    auto_check_timer_ = nullptr;
    if (auto_install_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(auto_install_timer_);
    }
    auto_install_timer_ = nullptr;
    cancel_sentinel_cleanup_timer();
}

void UpdateChecker::cancel_sentinel_cleanup_timer() {
    if (sentinel_cleanup_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(sentinel_cleanup_timer_);
    }
    sentinel_cleanup_timer_ = nullptr;
}

UpdateChecker::AutoUpdateNow UpdateChecker::auto_update_now_from_system() {
    AutoUpdateNow now;
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    if (localtime_r(&t, &local) != nullptr) {
        now.local_minute_of_day = local.tm_hour * 60 + local.tm_min;
        now.local_day = (local.tm_year + 1900) * 1000 + local.tm_yday;
    }
    now.seconds_since_touch =
        lv_is_initialized() ? static_cast<int64_t>(lv_display_get_inactive_time(nullptr) / 1000)
                            : 0;
    return now;
}

helix::update::AutoUpdateDecision UpdateChecker::auto_update_tick(const AutoUpdateNow& now) {
    using helix::update::AutoUpdateDecision;
    helix::update::AutoUpdateInputs in;
    in.mode = helix::update::effective_auto_update_mode(
        SystemSettingsManager::instance().get_auto_update_mode(),
        helix::update::auto_rollback_supported());
    in.local_minute_of_day = now.local_minute_of_day;
    in.seconds_since_touch = now.seconds_since_touch;
    auto& print_state = get_printer_state().print_state();
    in.lifecycle = print_state.get_print_lifecycle();
    in.plr_pending = print_state.is_plr_snapshot_valid();
    in.klippy_ready =
        lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) ==
        static_cast<int>(KlippyState::READY);

    std::string version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_ == Status::UpdateAvailable && cached_info_ && !cached_info_->is_downgrade &&
            helix::release_is_verified(*cached_info_)) {
            version = cached_info_->version;
        }
    }
    const bool installed_before_restart =
        !version.empty() &&
        Config::get_instance()->get<std::string>(kAutoInstalledVersionKey, "") == version;
    if (installed_before_restart) {
        spdlog::debug("[UpdateChecker] Auto-update: v{} was already installed and the running "
                      "build still differs from it; not installing it again",
                      version);
    }
    // A version still on trial under the launcher's rollback guard settles first.
    in.update_available = !version.empty() && !is_version_dismissed(version) &&
                          version != auto_install_attempted_version_ && !installed_before_restart &&
                          !download_in_flight() && !helix::update::rollback_guard_armed();

    if (now.local_day == auto_skip_day_) {
        return AutoUpdateDecision::Wait;
    }
    const AutoUpdateDecision decision = helix::update::decide_auto_update(in);
    if (decision == AutoUpdateDecision::RetryTomorrow) {
        auto_skip_day_ = now.local_day;
        spdlog::info("[UpdateChecker] Auto-update: v{} waits for tomorrow night (print or "
                     "power-loss resume pending)",
                     version);
    } else if (decision == AutoUpdateDecision::InstallNow) {
        spdlog::info("[UpdateChecker] Auto-update: installing v{} overnight", version);
        auto_install_attempted_version_ = version;
        if (auto_install_hook_) {
            auto_install_hook_();
        } else {
            start_download(InstallOrigin::Automatic);
        }
    }
    return decision;
}

void UpdateChecker::stop_auto_check() {
    if (auto_check_timer_) {
        cancel_auto_check_timer();
        spdlog::debug("[UpdateChecker] Auto-check timer stopped");
    }
}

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
    spdlog::info("[UpdateChecker] {} signature verified", manifest_url);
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

void UpdateChecker::add_changelog_notes(ReleaseInfo& info) {
    // A channel manifest carries sparse notes; CHANGELOG.md on GitHub has the full entry.
    // A release read from GitHub already carries its body.
    if (!info.signature_verified)
        return;
    auto changelog = fetch_changelog_for_version(info.version);
    if (!changelog.empty()) {
        info.release_notes = std::move(changelog);
    }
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

void UpdateChecker::report_result(Status status, std::optional<ReleaseInfo> info,
                                  const std::string& error) {
    if (cancelled_ || shutting_down_) {
        spdlog::debug("[UpdateChecker] Skipping result report (cancelled/shutting down)");
        return;
    }

    Callback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_ = status;
        error_message_ = error;

        if (status == Status::UpdateAvailable && info) {
            cached_info_ = info;
        } else if (status == Status::UpToDate) {
            cached_info_.reset();
        }
        // On Error, keep previous cached_info_ in case it was valid

        callback = pending_callback_;
    }

    spdlog::debug("[UpdateChecker] Dispatching to LVGL thread");
    async_lifetime_.defer("UpdateChecker::do_check_complete", [this, callback, status, info,
                                                               error]() {
        spdlog::debug("[UpdateChecker] Executing on LVGL thread");

        if (subjects_initialized_) {
            lv_subject_set_int(&status_subject_, static_cast<int>(status));

            if (status == Status::UpdateAvailable && info) {
                shown_ = {status, info->version, info->is_downgrade, ""};
                render_version_text();
                lv_subject_set_string(&new_version_subject_, info->version.c_str());
            } else if (status == Status::UpToDate) {
                shown_ = {status, "", false, ""};
                render_version_text();
                lv_subject_set_string(&new_version_subject_, "");
            } else if (status == Status::Error) {
                // An Error carrying a release means the release is the problem: the
                // check refused it.
                const auto refusal = info ? check_refusal(*info, this_build_release_asset_keys())
                                          : CheckRefusal::None;
                const bool refused = refusal != CheckRefusal::None;
                shown_ = {status, refused ? info->version : "", false, refused ? "" : error,
                          refusal};
                render_version_text();
                lv_subject_set_string(&new_version_subject_, "");
            }
        }

        if (callback) {
            callback(status, info);
        }
    });
}
