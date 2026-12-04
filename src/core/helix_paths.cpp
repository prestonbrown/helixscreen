// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/helix_paths.h"

#include "core/file_io.h"
#include "helix_fs.h"

#include <atomic>
#include <cstdlib>
#include <string>
#include <thread>

#if !defined(HELIX_PLATFORM_ESP32)
#include <sys/statvfs.h> // newlib (ESP-IDF) has no statvfs
#endif
#if defined(__linux__)
#include <sys/vfs.h> // statfs + f_type; Linux-only, no portable equivalent
#endif
#include <unistd.h>

namespace helix::paths {

namespace hfs = helix::fs;

bool is_writable_dir(const std::string& dir) {
    if (dir.empty()) {
        return false;
    }
    // access(W_OK) also returns non-zero for a nonexistent path (ENOENT).
    return ::access(dir.c_str(), W_OK) == 0;
}

std::uint64_t available_space(const std::string& dir) {
#if defined(HELIX_PLATFORM_ESP32)
    // newlib has no statvfs, so this answers a fixed budget: large enough
    // that probe_writable()'s min_free_bytes check does not refuse every
    // directory. The firmware's storage_mount.c reads a mount's real free
    // space through esp_littlefs_info(); this helper does not.
    (void)dir;
    return 64ULL * 1024 * 1024;
#else
    struct statvfs vfs {};
    if (::statvfs(dir.c_str(), &vfs) != 0) {
        return 0;
    }
    // Cast BOTH operands to uint64_t before multiplying. On 32-bit platforms
    // (pi32/armhf, MIPS32) f_bavail/f_frsize are 32-bit and the product wraps
    // for any filesystem larger than ~4 GiB.
    return static_cast<std::uint64_t>(vfs.f_bavail) * static_cast<std::uint64_t>(vfs.f_frsize);
#endif
}

bool is_ram_backed(const std::string& dir) {
#if defined(__linux__)
    if (dir.empty()) {
        return false;
    }
    // Magic numbers rather than <linux/magic.h>: that header is absent from
    // some cross toolchains, and these two values are fixed ABI.
    //
    // f_type is __fsword_t: a SIGNED 32-bit int on 32-bit targets (armv7, MIPS)
    // and a signed 64-bit long on 64-bit ones. RAMFS_MAGIC has its top bit set,
    // so comparing it directly sign-extends on the 64-bit side and never
    // matches. Narrow to 32 bits first — every filesystem magic is a 32-bit
    // value — and the comparison holds on both widths.
    struct statfs fs {};
    if (::statfs(dir.c_str(), &fs) != 0) {
        return false;
    }
    const auto type = static_cast<std::uint32_t>(fs.f_type);
    return type == 0x01021994U /* tmpfs */ || type == 0x858458f6U /* ramfs */;
#else
    // macOS is a development host and has no tmpfs; ESP32 has no statfs.
    (void)dir;
    return false;
#endif
}

bool probe_writable(const std::string& dir, std::uint64_t min_free_bytes) {
    if (dir.empty()) {
        return false;
    }

    // Space check first (skipped when min_free_bytes == 0). available_space()
    // also returns 0 when statvfs fails on a nonexistent dir, so a short-space
    // request against a missing dir short-circuits here.
    if (min_free_bytes > 0 && available_space(dir) < min_free_bytes) {
        return false;
    }

    // Name is unique per process, per thread, AND per call: getpid() alone is
    // process-wide, so two threads of the same process probing the same dir
    // would collide. Appending the thread id plus a monotonic counter makes each
    // probe file distinct even under concurrent same-process, same-dir probes.
    static std::atomic<std::uint64_t> probe_counter{0};
    // Built with += rather than fmt: std::thread::id's only fmt formatter goes
    // through an ostream that imbues std::locale.
    const std::string test_file =
        strip_trailing_slash(dir) + "/.helix_write_test." + std::to_string(::getpid()) + '.' +
        std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + '.' +
        std::to_string(probe_counter.fetch_add(1));

    // False when the dir is missing, read-only, or full. A full disk can create
    // the file and fail the write, so the probe is removed either way.
    const bool wrote = helix::text_io::write_file(test_file, "x");

    hfs::remove(test_file);

    return wrote;
}

std::string first_writable_dir(const std::vector<std::string>& candidates,
                               std::uint64_t min_free_bytes) {
    for (const std::string& dir : candidates) {
        if (probe_writable(dir, min_free_bytes)) {
            return dir;
        }
    }
    return "";
}

bool ensure_dir(const std::string& path) {
    // True when `path` is a directory afterwards, including when it already was.
    return hfs::create_directories(path);
}

std::string deepest_existing_dir(const std::string& path) {
    if (path.empty())
        return "";
    std::string p = path;
    while (!p.empty()) {
        if (hfs::is_directory(p))
            return p;
        std::string parent{hfs::parent_path(p)};
        if (parent == p)
            break;
        p = std::move(parent);
    }
    return "";
}

bool can_create_dir(const std::string& path) {
    const std::string anchor = deepest_existing_dir(path);
    return !anchor.empty() && is_writable_dir(anchor);
}

std::string home() {
    const char* h = std::getenv("HOME");
    if (!h || h[0] == '\0') {
        return "";
    }
    if (h[0] != '/') {
        return ""; // not an absolute path
    }
    // Reject control characters: a HOME holding one comes from a damaged
    // environment block and is not a path to build under.
    for (const char* p = h; *p; ++p) {
        if (static_cast<unsigned char>(*p) < 0x20) {
            return "";
        }
    }
    return h;
}

std::vector<std::string> xdg_cache_bases() {
    std::vector<std::string> bases;
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] != '\0') {
        bases.emplace_back(xdg);
    }
    const std::string h = home();
    if (!h.empty()) {
        bases.push_back(h + "/.cache");
    }
    return bases;
}

std::string xdg_data_home() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && xdg[0] != '\0') {
        return xdg;
    }
    const std::string h = home();
    if (!h.empty()) {
        return h + "/.local/share";
    }
    return "";
}

std::string dirname(const std::string& path) {
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    const auto slash = p.find_last_of('/');
    if (slash == std::string::npos) {
        return "."; // bare filename (or empty) → current directory
    }
    if (slash == 0) {
        return "/"; // sits at the filesystem root
    }
    return p.substr(0, slash);
}

std::string expand_home(const std::string& path, const std::string& home) {
    if (home.empty()) {
        return path;
    }
    for (const char* prefix : {"${HOME}", "$HOME", "~"}) {
        const std::string p(prefix);
        if (path.compare(0, p.size(), p) == 0 &&
            (path.size() == p.size() || path[p.size()] == '/')) {
            return home + path.substr(p.size());
        }
    }
    return path;
}

std::string strip_trailing_slash(const std::string& path) {
    std::string s = path;
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

std::string write_target(const std::string& path) {
    if (!hfs::is_symlink(path))
        return path;
    if (auto real = hfs::canonical(path))
        return *real;
    // Dangling: the file the link names, so the save re-creates it and the link
    // stays. A destination whose directory is gone has nothing to re-create.
    const auto dest = hfs::read_symlink(path);
    if (!dest || dest->empty())
        return path;
    const std::string resolved =
        (*dest)[0] == '/' ? *dest : hfs::join_path(std::string(hfs::parent_path(path)), *dest);
    // A destination with no directory part sits in the current directory.
    const std::string_view parent = hfs::parent_path(resolved);
    return hfs::is_directory(parent.empty() ? std::string(".") : std::string(parent)) ? resolved
                                                                                      : path;
}

} // namespace helix::paths
