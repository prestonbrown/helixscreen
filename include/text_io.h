// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// File and text helpers with no iostreams and no std::locale. On ESP32 a single
// std::locale reference links every libstdc++ facet (~184K), so code in the
// ESP32 cut reads, writes, splits and parses through these instead.

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace helix::text_io {

// ---------------------------------------------------------------------------
// Whole files
// ---------------------------------------------------------------------------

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

/// Replace `path` atomically: write a staging file unique to this call
/// (`path.<pid>.<n>.tmp`), close, rename over `path`. Concurrent writers of one
/// path each land whole; the last rename wins.
/// On failure the tmp is removed, `path` is untouched, and errno holds the
/// failing call's error. A symlink at `path` is written through, not replaced:
/// the save goes to helix::paths::write_target(path), so the link survives.
bool write_file_atomic(const std::string& path, std::string_view data,
                       Durability durability = Durability::None);

// ---------------------------------------------------------------------------
// Streaming files, for inputs too big to hold (G-code) and incremental writes
// ---------------------------------------------------------------------------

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
/// returned, and nothing is returned for an empty file.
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
    File file_;
    char delim_;
    bool last_had_delimiter_ = false;
};

// ---------------------------------------------------------------------------
// Splitting text already in memory
// ---------------------------------------------------------------------------

/// Records of `text` split on `delim`, with the same results a
/// `while (std::getline(stream, line, delim))` loop produces:
/// "" -> none, "a" -> {a}, "a\n" -> {a}, "a\n\nb" -> {a, "", b}.
/// Views point into `text`, which must outlive the loop.
class Lines {
  public:
    class iterator {
      public:
        using value_type = std::string_view;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::input_iterator_tag;
        using pointer = const std::string_view*;
        using reference = const std::string_view&;

        iterator() = default;
        iterator(std::string_view text, char delim)
            : text_(text), delim_(delim), pos_(0), done_(false) {
            advance();
        }
        reference operator*() const {
            return cur_;
        }
        pointer operator->() const {
            return &cur_;
        }
        iterator& operator++() {
            advance();
            return *this;
        }
        iterator operator++(int) {
            iterator old = *this;
            advance();
            return old;
        }
        friend bool operator==(const iterator& a, const iterator& b) {
            return a.done_ == b.done_ && (a.done_ || a.pos_ == b.pos_);
        }
        friend bool operator!=(const iterator& a, const iterator& b) {
            return !(a == b);
        }

      private:
        void advance() {
            if (pos_ >= text_.size()) {
                done_ = true;
                return;
            }
            size_t end = text_.find(delim_, pos_);
            if (end == std::string_view::npos) {
                cur_ = text_.substr(pos_);
                pos_ = text_.size();
            } else {
                cur_ = text_.substr(pos_, end - pos_);
                pos_ = end + 1;
            }
        }

        std::string_view text_;
        char delim_ = '\n';
        size_t pos_ = 0;
        std::string_view cur_;
        bool done_ = true;
    };

    Lines(std::string_view text, char delim) : text_(text), delim_(delim) {}
    iterator begin() const {
        return iterator(text_, delim_);
    }
    iterator end() const {
        return iterator();
    }

  private:
    std::string_view text_;
    char delim_;
};

inline Lines lines(std::string_view text, char delim = '\n') {
    return Lines(text, delim);
}

/// Whitespace-separated tokens, as successive `stream >> token` reads give
/// them (C-locale whitespace: space \t \n \v \f \r). Views point into `s`.
inline std::vector<std::string_view> split_ws(std::string_view s) {
    constexpr std::string_view ws = " \t\n\v\f\r";
    std::vector<std::string_view> out;
    size_t pos = s.find_first_not_of(ws);
    while (pos != std::string_view::npos) {
        size_t end = s.find_first_of(ws, pos);
        out.push_back(s.substr(pos, end == std::string_view::npos ? end : end - pos));
        pos = s.find_first_not_of(ws, end == std::string_view::npos ? s.size() : end);
    }
    return out;
}

/// `s` without leading and trailing C-locale whitespace (space \t \n \v \f \r).
/// The view points into `s`; "" when `s` is all whitespace.
inline std::string_view trim(std::string_view s) {
    constexpr std::string_view ws = " \t\n\v\f\r";
    const size_t first = s.find_first_not_of(ws);
    if (first == std::string_view::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(ws) - first + 1);
}

/// The records of lines(), each trimmed and copied; a blank one keeps its place.
inline std::vector<std::string> split_trimmed(std::string_view text, char delim) {
    std::vector<std::string> fields;
    for (std::string_view field : lines(text, delim)) {
        fields.emplace_back(trim(field));
    }
    return fields;
}

/// The longest prefix of `s` that fits in @p max_bytes without ending inside a
/// multi-byte UTF-8 codepoint. The view points into `s`.
inline std::string_view utf8_prefix(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return s;
    }
    size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) {
        --end;
    }
    return s.substr(0, end);
}

/// The first UTF-8 codepoint of `s`, its length read from the lead byte; ""
/// when `s` is empty. The view points into `s`.
inline std::string_view utf8_first_codepoint(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const auto lead = static_cast<unsigned char>(s.front());
    const size_t length = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    return s.substr(0, length);
}

/// ASCII-only case mapping: bytes outside A-Z / a-z pass through untouched,
/// whatever the process locale.
inline std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

/// Whether Klipper cuts a G-code line at @p c, quoting or not: every release
/// drops everything after ';', and releases that parse extended parameters
/// with a regex end them at '#' or '*'. quote_gcode_param() cannot carry these.
inline bool klipper_cuts_line_at(char c) {
    return c == '#' || c == ';' || c == '*';
}

/// Whether @p value holds a character klipper_cuts_line_at().
inline bool klipper_cuts_line_in(std::string_view value) {
    return value.find_first_of("#;*") != std::string_view::npos;
}

/// @p value as one quoted G-code parameter value (`"..."`), which Klipper's
/// extended-command parser splits like a shell word: quotes and backslashes are
/// escaped, and a line break, which would end the command, becomes a space.
inline std::string quote_gcode_param(std::string_view value) {
    std::string quoted;
    quoted.reserve(value.size() + 2);
    quoted += '"';
    for (char c : value) {
        if (c == '\n' || c == '\r') {
            quoted += ' ';
        } else {
            if (c == '\\' || c == '"')
                quoted += '\\';
            quoted += c;
        }
    }
    quoted += '"';
    return quoted;
}

namespace detail {
inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}
} // namespace detail

// Case-insensitive matching folds A-Z/a-z only, like to_lower(): every other
// byte, UTF-8 included, must match exactly, whatever the process locale.
// These are the only case-insensitive comparisons app code should use.

/// Whether @p a and @p b are the same text under to_lower(). Two empty
/// strings are equal.
inline bool equals_ignore_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (detail::ascii_lower(a[i]) != detail::ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

/// Whether @p text ends with @p suffix, ignoring ASCII case.
inline bool ends_with_ignore_case(std::string_view text, std::string_view suffix) {
    return suffix.size() <= text.size() &&
           equals_ignore_case(text.substr(text.size() - suffix.size()), suffix);
}

/// Whether @p haystack contains @p needle under to_lower().
///
/// An empty needle matches NOTHING, not everything as std::string::find's
/// "found at 0" would have it: a caller searching for an unset or blank term
/// must not see every string match. A caller that wants "empty filter shows
/// all" says so before calling.
inline bool contains_ignore_case(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() &&
               detail::ascii_lower(haystack[i + j]) == detail::ascii_lower(needle[j])) {
            ++j;
        }
        if (j == needle.size()) {
            return true;
        }
    }
    return false;
}

inline std::string to_upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Numbers. Strict: the whole view must be the number, no surrounding
// whitespace. One leading '+' is accepted, as std::stoi/stod and >> accept it.
// Always '.' as the decimal point, whatever the process locale.
// ---------------------------------------------------------------------------

/// An integer of type T in `base` (2-36, no "0x" prefix). nullopt on empty
/// input, trailing characters, a sign T cannot hold, or overflow of T.
template <typename T = long long> std::optional<T> parse_int(std::string_view s, int base = 10) {
    static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
    if (s.size() > 1 && s[0] == '+' && s[1] != '-' && s[1] != '+') {
        s.remove_prefix(1);
    }
    if (s.empty()) {
        return std::nullopt;
    }
    T value{};
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, base);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return value;
}

/// A decimal floating-point number ("1.5", "-2e3", "inf", "nan"). nullopt on
/// empty input, trailing characters or out-of-range magnitude.
std::optional<double> parse_double(std::string_view s);

namespace detail {
/// parse_double's contract read through strtod. It is parse_double wherever the
/// standard library has no floating-point from_chars, and on the ESP32, where
/// libstdc++'s from_chars links about 20KB of tables the image has no room for.
std::optional<double> parse_double_strtod(std::string_view s);

/// The longest floating-point prefix of @p text, read through the locale-mapped
/// strtod (strtof when @p single). consumed is 0 when there is no number.
struct FloatScan {
    double value;
    size_t consumed;
    bool out_of_range;
};
FloatScan scan_float(std::string_view text, bool single);
} // namespace detail

// Scanning helpers: read several fields off one line, scanf-style.

/// Skips ASCII whitespace at the front of @p s, as a scanf conversion does.
inline void skip_ws(std::string_view& s) {
    size_t n = 0;
    while (n < s.size() && (s[n] == ' ' || (s[n] >= '\t' && s[n] <= '\r'))) {
        ++n;
    }
    s.remove_prefix(n);
}

/// scanf's literal matching: a space in @p lit matches any run of whitespace
/// (including none), every other character must match exactly. Advances @p s
/// past the match and returns true; leaves @p s untouched on a mismatch.
inline bool consume_literal(std::string_view& s, std::string_view lit) {
    std::string_view rest = s;
    for (const char c : lit) {
        if (c == ' ') {
            skip_ws(rest);
        } else if (!rest.empty() && rest.front() == c) {
            rest.remove_prefix(1);
        } else {
            return false;
        }
    }
    s = rest;
    return true;
}

/// scanf's "%<max_width>s": skips whitespace, then takes up to @p max_width
/// non-whitespace characters and advances @p s past them. nullopt (@p s
/// unchanged) when only whitespace or nothing is left.
inline std::optional<std::string_view> scan_word(std::string_view& s, size_t max_width) {
    std::string_view rest = s;
    skip_ws(rest);
    size_t n = 0;
    while (n < rest.size() && n < max_width && rest[n] != ' ' &&
           !(rest[n] >= '\t' && rest[n] <= '\r')) {
        ++n;
    }
    if (n == 0) {
        return std::nullopt;
    }
    const std::string_view word = rest.substr(0, n);
    rest.remove_prefix(n);
    s = rest;
    return word;
}

/// parse_leading that also advances @p s past the number, for reading several
/// values off one line (scanf's "%d:%d" shape). Leading whitespace is skipped
/// and counted as consumed. @p max_width bounds the characters the number may
/// span after the whitespace, sign included, like scanf's "%2d". @p s is
/// unchanged on failure.
template <typename T>
std::optional<T> scan_number(std::string_view& s, int base = 10, size_t max_width = SIZE_MAX) {
    static_assert(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>);
    std::string_view rest = s;
    skip_ws(rest);
    const std::string_view field = rest.substr(0, max_width);
    size_t consumed = 0;
    std::optional<T> out;
    if constexpr (std::is_floating_point_v<T>) {
        static_assert(!std::is_same_v<T, long double>);
        const auto scan = detail::scan_float(field, std::is_same_v<T, float>);
        consumed = scan.consumed;
        if (scan.consumed != 0 && !scan.out_of_range) {
            out = static_cast<T>(scan.value);
        }
    } else if constexpr (std::is_signed_v<T>) {
        const std::string buf(field); // strto* reads up to a terminator
        const char* begin = buf.c_str();
        char* end = nullptr;
        errno = 0;
        const long long v = std::strtoll(begin, &end, base);
        consumed = static_cast<size_t>(end - begin);
        if (end != begin && errno != ERANGE && v >= std::numeric_limits<T>::min() &&
            v <= std::numeric_limits<T>::max()) {
            out = static_cast<T>(v);
        }
    } else {
        // strtoul/strtoull negate a leading '-' in the unsigned type, so "-1" is
        // the maximum rather than an error, as std::stoul and std::stoull return.
        using Wide = std::conditional_t<(sizeof(T) <= sizeof(unsigned long)), unsigned long,
                                        unsigned long long>;
        const std::string buf(field);
        const char* begin = buf.c_str();
        char* end = nullptr;
        errno = 0;
        const Wide v = std::is_same_v<Wide, unsigned long> ? std::strtoul(begin, &end, base)
                                                           : std::strtoull(begin, &end, base);
        consumed = static_cast<size_t>(end - begin);
        if (end != begin && errno != ERANGE && v <= std::numeric_limits<T>::max()) {
            out = static_cast<T>(v);
        }
    }
    if (out) {
        rest.remove_prefix(consumed);
        s = rest;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Numbers by std::sto* rules: leading whitespace skipped, the number read up to
// the first character that cannot continue it, the rest ignored ("12abc" is 12,
// "3.9" is 3 as an int). nullopt exactly where the std:: form throws: no number
// at all, or a value outside T. The non-throwing drop-in for std::stoi, stol,
// stoll, stoul, stoull, stof and stod; prefer parse_int/parse_double where a
// caller has no reason to accept trailing text.
// ---------------------------------------------------------------------------

template <typename T> std::optional<T> parse_leading(std::string_view s, int base = 10) {
    return scan_number<T>(s, base);
}

} // namespace helix::text_io
