// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <unistd.h>

namespace helix::test {

/// Just the <pid>_<rand> part, for names inside a directory the caller already
/// controls (cache keys, relative file names) rather than paths of their own.
inline std::string unique_suffix() {
    return std::to_string(::getpid()) + "_" + std::to_string(std::rand());
}

/// A scratch-dir path under the system temp dir that no concurrently running
/// test process can produce. Parallel Catch2 shards are separate processes
/// whose rand() sequences are identical, so a name built from rand() alone is
/// shared by the two shards a source file splits across, and their fixtures'
/// create/save/remove_all race on one directory - the losing destructor's
/// filesystem_error escapes as SIGABRT. getpid() separates the processes,
/// rand() separates fixtures within one process.
inline std::string unique_temp_dir(const std::string& prefix) {
    return std::filesystem::temp_directory_path().string() + "/" + prefix + "_" + unique_suffix();
}

/// Where a path stays on disk: /tmp is RAM-backed on many distros, and code that
/// tells volatile storage from durable treats the two differently.
inline constexpr const char* kDurableTempRoot = "/var/tmp";

/// Staging files text_io::write_file_atomic left beside @p path
/// (`<name>.<pid>.<n>.tmp`). Zero after every write that returned.
inline int staging_files_beside(const std::string& path) {
    const std::filesystem::path p(path);
    const std::string prefix = p.filename().string() + ".";
    int count = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(p.parent_path(), ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind(prefix, 0) == 0 && name.size() > 4 &&
            name.compare(name.size() - 4, 4, ".tmp") == 0) {
            ++count;
        }
    }
    return count;
}

/// A scratch-file path under the system temp dir, same uniqueness contract.
inline std::string unique_temp_file(const std::string& prefix, const std::string& ext) {
    return unique_temp_dir(prefix) + "." + ext;
}

/// A scratch directory of this process's own, made on construction and removed
/// with everything in it on destruction, along the path a failed REQUIRE leaves.
/// When the directory cannot be made its path still names no other process's,
/// and the first write into it fails where the case sees it.
class ScopedTempDir {
  public:
    explicit ScopedTempDir(const std::string& prefix) : path_(unique_temp_dir(prefix)) {
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
    }
    /// The same directory under @p root, for a case that needs kDurableTempRoot.
    ScopedTempDir(const std::string& prefix, const std::string& root)
        : path_(root + "/" + prefix + "_" + unique_suffix()) {
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::string& path() const {
        return path_;
    }
    /// A path inside the directory. Nothing is made at it: file("a/b.json")
    /// names a file whose parent the code under test has to create.
    std::string file(const std::string& name) const {
        return path_ + "/" + name;
    }

  private:
    std::string path_;
};

} // namespace helix::test
