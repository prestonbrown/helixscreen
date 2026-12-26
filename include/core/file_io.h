// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// File reading and writing with no iostreams and no std::locale. On ESP32 a
// single std::locale reference links every libstdc++ facet (~184K), so code in
// the ESP32 cut reads and writes files through these instead of fstream.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace helix::text_io {

// Whole files

/// The whole file, byte for byte (embedded NULs and CRLF kept), or its first
/// @p max_bytes when it is longer. nullopt when the file cannot be opened or a
/// read fails; an empty file is "".
std::optional<std::string>
read_file(const std::string& path, std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

/// The first line, as one std::getline would read it: the '\n' is removed, a
/// '\r' before it is kept. "" for an empty file; nullopt only when the file
/// cannot be opened.
std::optional<std::string> read_first_line(const std::string& path);

/// Size in bytes from stat(). nullopt when stat fails.
std::optional<std::uint64_t> file_size(const std::string& path);

/// Create or truncate `path` and write `data`. false on any open, write or
/// close failure, with errno from the failing call.
bool write_file(const std::string& path, std::string_view data);

enum class Durability {
    None,  ///< tmp + rename: readers see the old file or the new one, never a torn one
    Fsync, ///< additionally fsync the tmp before rename and the directory after it
};

/// The permissions, and optionally the owner, a saved file is to have.
struct FileIdentity {
    mode_t mode = 0644;
    uid_t uid = static_cast<uid_t>(-1); ///< -1 leaves the owner and group alone
    gid_t gid = static_cast<gid_t>(-1);
    /// Name for the staging file, appended to the target, in place of one per call. For
    /// a file that holds a password: the next save overwrites what a power cut left
    /// behind. The caller keeps its writers of one path from overlapping.
    const char* staging_suffix = nullptr;
};

/// Replace `path` atomically: write a staging file unique to this call
/// (`path.<pid>.<n>.tmp`), close, rename over `path`. Concurrent writers of one
/// path each land whole; the last rename wins.
/// On failure the tmp is removed, `path` is untouched, and errno holds the
/// failing call's error. A symlink at `path` is written through, not replaced:
/// the save goes to helix::paths::write_target(path), so the link survives.
/// Without `identity` the new file gets the process's default permissions. With
/// it, the staging file is created no wider than identity->mode (contents may be
/// secret) and then set to exactly that; a refused owner change is ignored.
bool write_file_atomic(const std::string& path, std::string_view data,
                       Durability durability = Durability::None,
                       const FileIdentity* identity = nullptr);

// Streaming files, for inputs too big to hold (G-code) and incremental writes

struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f) {
            std::fclose(f);
        }
    }
};
using File = std::unique_ptr<std::FILE, FileCloser>;

/// fopen with ownership. `mode` is fopen's ("rb", "wb", "ab"). Empty on failure,
/// errno set. Opens files past 2GB on 32-bit targets too.
File open_file(const std::string& path, const char* mode);

/// fseek with a 64-bit offset on every target. `whence` is SEEK_SET/CUR/END.
bool seek(std::FILE* f, std::int64_t offset, int whence);

/// The current position as a 64-bit offset. nullopt on failure.
std::optional<std::int64_t> tell(std::FILE* f);

/// fwrite all of `data`. false on a short write.
bool write_all(std::FILE* f, std::string_view data);

/// Flush and close, reporting what ofstream's good() would have: false if any
/// buffered write or the close itself failed. `f` is empty afterwards.
bool close(File& f);

/// Reads a file one delimited record at a time with std::getline's contract:
/// the delimiter is removed, a final record with no delimiter is still
/// returned, and nothing is returned for an empty file. Reads the file in
/// chunks and finds delimiters with memchr: a multi-megabyte G-code parse
/// otherwise spends most of its time in per-character getc.
class LineReader {
  public:
    explicit LineReader(const std::string& path, char delim = '\n');

    /// False when the file could not be opened.
    explicit operator bool() const {
        return file_ != nullptr;
    }

    /// Next record into `line`. False at end of file or on a read error.
    bool next(std::string& line);

    /// Whether the record `next()` last returned ended with the delimiter,
    /// i.e. false only for a final record the file did not terminate.
    bool last_had_delimiter() const {
        return last_had_delimiter_;
    }

  private:
    /// Refills buf_ from the file. False at end of file or on a read error.
    bool fill();

    File file_;
    char delim_;
    bool last_had_delimiter_ = false;
    bool at_end_ = false;
    std::vector<char> buf_;
    std::size_t pos_ = 0;
    std::size_t len_ = 0;
};

} // namespace helix::text_io
