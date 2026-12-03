// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "user_icons.h"

#include "core/file_io.h"
#include "fnv1a.h"
#include "lvgl.h"
#include "lvgl_image_writer.h"
#include "stb_alloc_budget.h"
#include "stb_image.h"
#include "stb_image_resize.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace helix::user_icons {

namespace {

constexpr size_t kMaxNameLength = 32;

/// Part of every cache key: raised whenever convert() would write a different bin for the
/// same file (2: color pictures became ARGB8888), so older caches convert again.
constexpr uint64_t kCacheFormat = 2;

/// Folder extensions in the order a duplicate name is resolved.
constexpr const char* kExtensions[] = {".png", ".jpg", ".jpeg", ".bmp"};

int extension_rank(std::string_view filename) {
    const size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos) {
        return -1;
    }
    std::string ext(filename.substr(dot));
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (size_t i = 0; i < std::size(kExtensions); ++i) {
        if (ext == kExtensions[i]) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// An O_RDONLY descriptor on @p path, or -1: a symlink, a FIFO, a device or a folder is
/// refused, and O_NONBLOCK keeps a FIFO from blocking the open.
int open_regular(const std::string& path, struct stat* st) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::fstat(fd, st) != 0 || !S_ISREG(st->st_mode)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/// The whole file, refusing a symlink, a non-regular file and anything over the cap.
Status read_source(const std::string& path, std::vector<uint8_t>& out) {
    struct stat st {};
    const int fd = open_regular(path, &st);
    if (fd < 0) {
        return Status::Missing;
    }
    if (static_cast<uint64_t>(st.st_size) > kMaxSourceBytes) {
        ::close(fd);
        return Status::TooLarge;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        const ssize_t n = ::read(fd, out.data() + got, out.size() - got);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(got);
    return Status::Ok;
}

/// Size, magic and declared dimensions of bytes already read.
Status check_bytes(const std::vector<uint8_t>& bytes, ImageFormat* format, int* w_out = nullptr,
                   int* h_out = nullptr) {
    const ImageFormat f = sniff_format(bytes.data(), bytes.size());
    if (format) {
        *format = f;
    }
    if (f == ImageFormat::Unknown) {
        return Status::NotImage;
    }
    int w = 0;
    int h = 0;
    int comp = 0;
    if (!stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &comp) ||
        w <= 0 || h <= 0) {
        return Status::Undecodable;
    }
    if (static_cast<uint32_t>(w) > kMaxSourceSide || static_cast<uint32_t>(h) > kMaxSourceSide) {
        return Status::TooManyPx;
    }
    if (w_out && h_out) {
        *w_out = w;
        *h_out = h;
    }
    return Status::Ok;
}

/// FNV-1a over @p v's bytes, least significant first on every host, so the key a
/// cache was written with reads the same on a big-endian one.
uint64_t fnv1a(uint64_t h, uint64_t v) {
    unsigned char bytes[8];
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<unsigned char>(v >> (i * 8));
    }
    return fnv1a64(bytes, sizeof(bytes), h);
}

} // namespace

ImageFormat sniff_format(const uint8_t* head, size_t size) {
    static constexpr uint8_t kPng[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (!head) {
        return ImageFormat::Unknown;
    }
    if (size >= sizeof(kPng) && std::memcmp(head, kPng, sizeof(kPng)) == 0) {
        return ImageFormat::Png;
    }
    if (size >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) {
        return ImageFormat::Jpeg;
    }
    if (size >= 2 && head[0] == 'B' && head[1] == 'M') {
        return ImageFormat::Bmp;
    }
    return ImageFormat::Unknown;
}

const char* extension_for(ImageFormat format) {
    switch (format) {
    case ImageFormat::Png:
        return ".png";
    case ImageFormat::Jpeg:
        return ".jpg";
    case ImageFormat::Bmp:
        return ".bmp";
    case ImageFormat::Unknown:
        break;
    }
    return "";
}

const char* mime_type_for(ImageFormat format) {
    switch (format) {
    case ImageFormat::Png:
        return "image/png";
    case ImageFormat::Jpeg:
        return "image/jpeg";
    case ImageFormat::Bmp:
        return "image/bmp";
    case ImageFormat::Unknown:
        break;
    }
    return "";
}

const char* status_reason(Status status) {
    switch (status) {
    case Status::Ok:
        return "ok";
    case Status::Missing:
        return "missing";
    case Status::Unreadable:
        return "unreadable";
    case Status::TooLarge:
        return "too_large";
    case Status::TooManyPx:
        return "too_many_pixels";
    case Status::NotImage:
        return "not_image";
    case Status::Undecodable:
        return "undecodable";
    case Status::Blank:
        return "blank";
    case Status::Duplicate:
        return "duplicate";
    case Status::OverLimit:
        return "limit";
    case Status::WriteFailed:
        return "write_failed";
    }
    return "invalid";
}

bool is_valid_name(std::string_view name) {
    return !name.empty() && name.size() <= kMaxNameLength &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
           });
}

std::string name_from_filename(std::string_view filename) {
    if (filename.empty() || filename.front() == '.' || extension_rank(filename) < 0) {
        return {};
    }
    const std::string_view stem = filename.substr(0, filename.rfind('.'));
    std::string name;
    for (unsigned char c : stem) {
        if (name.size() == kMaxNameLength) {
            break;
        }
        const auto lower = static_cast<unsigned char>(std::tolower(c));
        const bool keep = (lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9') ||
                          c == '-' || c == '_';
        name.push_back(keep ? static_cast<char>(lower) : '_');
    }
    return is_valid_name(name) ? name : std::string();
}

bool is_custom_source(std::string_view source) {
    return source.substr(0, kSourcePrefix.size()) == kSourcePrefix &&
           is_valid_name(source.substr(kSourcePrefix.size()));
}

std::string icon_source(std::string_view name) {
    return std::string(kSourcePrefix) + std::string(name);
}

std::string name_of(std::string_view source) {
    return is_custom_source(source) ? std::string(source.substr(kSourcePrefix.size()))
                                    : std::string();
}

IconStyle classify(const uint8_t* rgba, uint32_t w, uint32_t h) {
    if (!rgba) {
        return IconStyle::Mono;
    }
    const size_t n = static_cast<size_t>(w) * h;
    size_t counted = 0;
    size_t chromatic = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = rgba + i * 4;
        if (p[3] < kCountedAlphaMin) {
            continue;
        }
        ++counted;
        const uint8_t hi = std::max({p[0], p[1], p[2]});
        const uint8_t lo = std::min({p[0], p[1], p[2]});
        if (hi - lo >= kChromaMin) {
            ++chromatic;
        }
    }
    return chromatic > 0 && chromatic * kColorShareDivisor >= counted ? IconStyle::Color
                                                                      : IconStyle::Mono;
}

std::optional<IconStyle> bin_style(const std::string& bin) {
    struct stat st {};
    const int fd = open_regular(bin, &st);
    if (fd < 0) {
        return std::nullopt;
    }
    lv_image_header_t header{};
    ssize_t n = 0;
    do {
        n = ::read(fd, &header, sizeof(header));
    } while (n < 0 && errno == EINTR);
    ::close(fd);
    if (n != static_cast<ssize_t>(sizeof(header)) || header.magic != LV_IMAGE_HEADER_MAGIC) {
        return std::nullopt;
    }
    if (header.cf == LV_COLOR_FORMAT_A8) {
        return IconStyle::Mono;
    }
    if (header.cf == LV_COLOR_FORMAT_ARGB8888) {
        return IconStyle::Color;
    }
    return std::nullopt;
}

const char* style_name(IconStyle style) {
    return style == IconStyle::Color ? "color" : "mono";
}

std::vector<uint8_t> mono_mask(const uint8_t* rgba, uint32_t w, uint32_t h) {
    const size_t n = static_cast<size_t>(w) * h;
    std::vector<uint8_t> mask(n, 0);
    if (!rgba) {
        return mask;
    }
    bool has_alpha = false;
    for (size_t i = 0; i < n && !has_alpha; ++i) {
        has_alpha = rgba[i * 4 + 3] != 255;
    }
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = rgba + i * 4;
        if (has_alpha) {
            mask[i] = p[3];
        } else {
            const uint32_t luma = (299u * p[0] + 587u * p[1] + 114u * p[2] + 500u) / 1000u;
            mask[i] = static_cast<uint8_t>(255u - std::min<uint32_t>(luma, 255u));
        }
    }
    return mask;
}

Status read_icon_file(const std::string& path, std::vector<uint8_t>& out) {
    return read_source(path, out);
}

Status check_file(const std::string& path, ImageFormat* format) {
    std::vector<uint8_t> bytes;
    const Status read = read_source(path, bytes);
    if (read != Status::Ok) {
        return read;
    }
    return check_bytes(bytes, format);
}

Status convert(const std::string& src_path, const std::string& out_bin) {
    std::vector<uint8_t> bytes;
    int w = 0;
    int h = 0;
    Status status = read_source(src_path, bytes);
    if (status == Status::Ok) {
        status = check_bytes(bytes, nullptr, &w, &h);
    }
    if (status != Status::Ok) {
        return status;
    }
    int channels = 0;
    uint8_t* rgba = nullptr;
    {
        // The memory a picture of the declared size needs, no more: a stream that
        // inflates past it fails here instead of taking the board's memory.
        const int len = static_cast<int>(bytes.size());
        StbAllocBudget budget(stb_decode_budget(
            w, h, bytes.size(), stbi_is_16_bit_from_memory(bytes.data(), len) != 0));
        rgba = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h,
                                     &channels, 4);
    }
    if (!rgba || w <= 0 || h <= 0) {
        stbi_image_free(rgba);
        return Status::Undecodable;
    }
    const int longest = std::max(w, h);
    const int out_w = std::max(1, (w * static_cast<int>(kIconSide) + longest / 2) / longest);
    const int out_h = std::max(1, (h * static_cast<int>(kIconSide) + longest / 2) / longest);

    if (classify(rgba, static_cast<uint32_t>(w), static_cast<uint32_t>(h)) == IconStyle::Color) {
        // Alpha-weighted, so a clear pixel's color does not bleed into the edge beside it.
        std::vector<uint8_t> argb(static_cast<size_t>(out_w) * out_h * 4);
        const bool scaled_ok =
            stbir_resize_uint8_srgb(rgba, w, h, 0, argb.data(), out_w, out_h, 0, 4, 3, 0) != 0;
        stbi_image_free(rgba);
        if (!scaled_ok) {
            return Status::Undecodable;
        }
        // LVGL's ARGB8888 holds B, G, R, A in memory.
        for (size_t i = 0; i < argb.size(); i += 4) {
            std::swap(argb[i], argb[i + 2]);
        }
        return write_lvgl_bin(out_bin, out_w, out_h, static_cast<uint8_t>(LV_COLOR_FORMAT_ARGB8888),
                              argb.data(), argb.size())
                   ? Status::Ok
                   : Status::WriteFailed;
    }

    const std::vector<uint8_t> mask =
        mono_mask(rgba, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
    stbi_image_free(rgba);
    if (std::none_of(mask.begin(), mask.end(), [](uint8_t a) { return a != 0; })) {
        return Status::Blank;
    }
    std::vector<uint8_t> scaled(static_cast<size_t>(out_w) * out_h);
    if (!stbir_resize_uint8(mask.data(), w, h, 0, scaled.data(), out_w, out_h, 0, 1)) {
        return Status::Undecodable;
    }
    if (!write_lvgl_bin(out_bin, out_w, out_h, static_cast<uint8_t>(LV_COLOR_FORMAT_A8),
                        scaled.data(), scaled.size())) {
        return Status::WriteFailed;
    }
    return Status::Ok;
}

std::string cache_key(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return {};
    }
#if defined(__APPLE__)
    const auto& mtime = st.st_mtimespec;
    const auto& ctime = st.st_ctimespec;
#else
    const auto& mtime = st.st_mtim;
    const auto& ctime = st.st_ctim;
#endif
    // The change time and inode tell apart two same-size files a copy gave one mtime.
    uint64_t h = kFnv1aOffsetBasis;
    for (const uint64_t v :
         {kCacheFormat, static_cast<uint64_t>(st.st_size), static_cast<uint64_t>(mtime.tv_sec),
          static_cast<uint64_t>(mtime.tv_nsec), static_cast<uint64_t>(ctime.tv_sec),
          static_cast<uint64_t>(ctime.tv_nsec), static_cast<uint64_t>(st.st_ino)}) {
        h = fnv1a(h, v);
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string cache_file(const std::string& cache_dir, std::string_view name, std::string_view key) {
    return cache_dir + "/" + std::string(name) + "." + std::string(key) + ".bin";
}

std::string failure_file(const std::string& cache_dir, std::string_view name,
                         std::string_view key) {
    return cache_dir + "/" + std::string(name) + "." + std::string(key) + ".failed";
}

Status status_from_reason(std::string_view reason) {
    for (Status s : {Status::Ok, Status::Missing, Status::Unreadable, Status::TooLarge,
                     Status::TooManyPx, Status::NotImage, Status::Undecodable, Status::Blank,
                     Status::Duplicate, Status::OverLimit, Status::WriteFailed}) {
        if (reason == status_reason(s)) {
            return s;
        }
    }
    return Status::Undecodable;
}

Status convert_once(const std::string& src_path, const std::string& cache_dir,
                    std::string_view name, std::string_view key) {
    // The failure record is written before the decode and removed unless the decode failed
    // in a way the same bytes always will, so a conversion that kills the process is not
    // tried again on every start.
    const std::string failed = failure_file(cache_dir, name, key);
    text_io::write_file(failed, status_reason(Status::Undecodable));
    const Status status = convert(src_path, cache_file(cache_dir, name, key));
    // Only what the same bytes would do again is remembered; a missing file or a full
    // disk may be different next time.
    const bool recurs = status == Status::NotImage || status == Status::TooManyPx ||
                        status == Status::Undecodable || status == Status::Blank;
    if (!recurs || !text_io::write_file(failed, status_reason(status))) {
        ::unlink(failed.c_str());
    }
    return status;
}

ImageFormat sniff_file(const std::string& path) {
    struct stat st {};
    const int fd = open_regular(path, &st);
    if (fd < 0) {
        return ImageFormat::Unknown;
    }
    uint8_t head[16];
    ssize_t n = 0;
    do {
        n = ::read(fd, head, sizeof(head));
    } while (n < 0 && errno == EINTR);
    ::close(fd);
    return n > 0 ? sniff_format(head, static_cast<size_t>(n)) : ImageFormat::Unknown;
}

Store::Store(std::string icons_dir, std::string cache_dir)
    : icons_dir_(std::move(icons_dir)), cache_dir_(std::move(cache_dir)) {}

bool Store::scan() {
    // name -> (extension rank, filename) of the file that wins it.
    std::map<std::string, std::pair<int, std::string>> winners;
    std::vector<Icon> losers;
    if (DIR* dir = ::opendir(icons_dir_.c_str())) {
        while (const dirent* e = ::readdir(dir)) {
            const std::string filename = e->d_name;
            const std::string name = name_from_filename(filename);
            if (name.empty()) {
                continue;
            }
            struct stat st {};
            if (::lstat((icons_dir_ + "/" + filename).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                continue; // a symlink, a folder or a device is never read
            }
            const int rank = extension_rank(filename);
            auto [it, inserted] = winners.try_emplace(name, rank, filename);
            if (!inserted) {
                auto& held = it->second;
                const bool beats =
                    rank < held.first || (rank == held.first && filename < held.second);
                losers.push_back({name, beats ? held.second : filename, Status::Duplicate});
                if (beats) {
                    held = {rank, filename};
                }
            }
        }
        ::closedir(dir);
    }

    std::vector<Icon> next;
    next.reserve(winners.size() + losers.size());
    std::set<std::string> keep; // cache and failure files a current source still matches
    size_t usable = 0;
    for (const auto& [name, held] : winners) {
        Icon icon{name, held.second, Status::Ok};
        const std::string src = icons_dir_ + "/" + icon.filename;
        std::error_code ec;
        const auto size = std::filesystem::file_size(src, ec);
        const std::string key = cache_key(src);
        if (ec || key.empty()) {
            icon.status = Status::Unreadable;
        } else if (size > kMaxSourceBytes) {
            icon.status = Status::TooLarge;
        } else {
            keep.insert(name + "." + key + ".bin");
            keep.insert(name + "." + key + ".failed");
            // A conversion that failed, or never finished, stays failed until the
            // file changes, across restarts.
            if (const auto reason = text_io::read_file(failure_file(cache_dir_, name, key), 64)) {
                icon.status = status_from_reason(*reason);
            }
        }
        if (icon.status == Status::Ok && ++usable > kMaxIcons) {
            icon.status = Status::OverLimit;
        }
        next.push_back(std::move(icon));
    }
    next.insert(next.end(), losers.begin(), losers.end());
    std::stable_sort(next.begin(), next.end(),
                     [](const Icon& a, const Icon& b) { return a.name < b.name; });
    icons_ = std::move(next);

    // Cache and failure files whose source is gone or changed.
    bool swept = false;
    if (DIR* dir = ::opendir(cache_dir_.c_str())) {
        std::vector<std::string> stale;
        while (const dirent* e = ::readdir(dir)) {
            const std::string f = e->d_name;
            const bool ours = (f.size() > 4 && f.compare(f.size() - 4, 4, ".bin") == 0) ||
                              (f.size() > 7 && f.compare(f.size() - 7, 7, ".failed") == 0);
            if (ours && !keep.count(f)) {
                stale.push_back(f);
            }
        }
        ::closedir(dir);
        for (const std::string& f : stale) {
            swept |= ::unlink((cache_dir_ + "/" + f).c_str()) == 0;
        }
    }
    return swept;
}

std::vector<std::string> Store::usable_names() const {
    std::vector<std::string> names;
    for (const Icon& icon : icons_) {
        if (icon.status == Status::Ok) {
            names.push_back(icon.name);
        }
    }
    return names;
}

const Icon* Store::find(std::string_view name) const {
    for (const Icon& icon : icons_) {
        if (icon.name == name && icon.status != Status::Duplicate) {
            return &icon;
        }
    }
    return nullptr;
}

Icon* Store::find_mut(std::string_view name) {
    return const_cast<Icon*>(static_cast<const Store*>(this)->find(name));
}

std::string Store::cached_bin(std::string_view name) {
    Icon* icon = find_mut(name);
    if (!icon || icon->status != Status::Ok) {
        return {};
    }
    const std::string src = icons_dir_ + "/" + icon->filename;
    const std::string key = cache_key(src);
    if (key.empty()) {
        icon->status = Status::Missing;
        return {};
    }
    const std::string bin = cache_file(cache_dir_, name, key);
    std::error_code ec;
    if (std::filesystem::exists(bin, ec)) {
        return bin;
    }
    std::filesystem::create_directories(cache_dir_, ec);
    const Status status = convert_once(src, cache_dir_, name, key);
    if (status != Status::Ok) {
        spdlog::warn("[UserIcons] {} cannot be an icon: {}", icon->filename, status_reason(status));
        icon->status = status;
        return {};
    }
    spdlog::info("[UserIcons] Imported {} as icon '{}'", icon->filename, icon->name);
    return bin;
}

std::optional<IconStyle> Store::style(std::string_view name) const {
    const Icon* icon = find(name);
    if (!icon || icon->status != Status::Ok) {
        return std::nullopt;
    }
    const std::string key = cache_key(icons_dir_ + "/" + icon->filename);
    return key.empty() ? std::nullopt : bin_style(cache_file(cache_dir_, name, key));
}

bool Store::is_converted(std::string_view name) const {
    const Icon* icon = find(name);
    if (!icon || icon->status != Status::Ok) {
        return true; // nothing left to convert
    }
    const std::string key = cache_key(icons_dir_ + "/" + icon->filename);
    std::error_code ec;
    return !key.empty() && std::filesystem::exists(cache_file(cache_dir_, name, key), ec);
}

} // namespace helix::user_icons
