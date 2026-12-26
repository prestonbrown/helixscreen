// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "platform_table.h"
#include "spdlog/spdlog.h"
#include "system/child_process.h"
#include "system/update_checker.h"
#include "update_checker_internal.h"

#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

using namespace helix;
using namespace helix::update_checker_detail;

namespace {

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

} // namespace

namespace helix::update_checker_detail {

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

} // namespace helix::update_checker_detail

int UpdateChecker::safe_exec(const std::vector<std::string>& args, const ChildEnvironment& base_env,
                             bool capture_stderr) {
    if (args.empty()) {
        return -1;
    }

    // Tools like tar and gunzip spawn subprocesses (gzip, sh) that need PATH,
    // and systemd services may clear it entirely. A bare name is looked up on
    // this PATH too (e.g. gunzip on BusyBox).
    ChildEnvironment env = base_env;
    env.ensure_path();

    helix::CaptureOptions options;
    options.capture_stdout = false;
    options.capture_stderr = capture_stderr;
    options.max_output = 4096;
    options.env = &env;
    helix::ChildCapture run = helix::run_child_capture(args, helix::kNoChildTimeout, options);
    if (!run.started) {
        if (run.start_errno == ENOENT) {
            spdlog::error("[UpdateChecker] '{}' is not on PATH; not running it", args[0]);
            return 127;
        }
        spdlog::error("[UpdateChecker] Could not start {}: {}", args[0], strerror(run.start_errno));
        return -1;
    }
    if (run.wait.outcome == ChildWaitOutcome::WaitFailed) {
        spdlog::error("[UpdateChecker] waitpid() failed: {}", strerror(run.wait.wait_errno));
        return -1;
    }

    const int exit_code = run.exit_code();
    std::string& stderr_output = run.output;
    if (exit_code != 0 && !stderr_output.empty()) {
        while (!stderr_output.empty() &&
               (stderr_output.back() == '\n' || stderr_output.back() == '\r')) {
            stderr_output.pop_back();
        }
        spdlog::error("[UpdateChecker] stderr from '{}': {}", args[0], stderr_output);
    }

    return exit_code;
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

} // namespace

namespace helix::update_checker_detail {

/// True if path ends with ".zip" (case-sensitive — we only produce lowercase).
bool path_is_zip(const std::string& path) {
    if (path.size() < 4) {
        return false;
    }
    return path.compare(path.size() - 4, 4, ".zip") == 0;
}

} // namespace helix::update_checker_detail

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
