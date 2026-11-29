// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// String helpers with no iostreams and no std::locale: splitting, trimming,
// UTF-8 prefixes and ASCII case. On ESP32 a single std::locale reference links
// every libstdc++ facet (~184K), so code in the ESP32 cut splits and compares
// text through these instead. Numbers are core/text_scan.h; files are
// core/file_io.h.

#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace helix::text_io {

// Splitting text already in memory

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

} // namespace helix::text_io
