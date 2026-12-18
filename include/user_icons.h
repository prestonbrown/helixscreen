// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file user_icons.h
 * @brief The user's own icons: one folder of PNG, JPG and BMP files, each converted once
 *        to a 128 px LVGL bin (prestonbrown/helixscreen#939)
 *
 * A file's icon is drawn wherever the source `custom:<name>` is used, through the image
 * icon glyph path (ui_icon_image.h). A mono picture is cached as an A8 mask and takes the
 * icon's variant or color like a built-in glyph; a picture whose pixels carry chroma is
 * cached as ARGB8888 and keeps its own colors. Nothing here touches LVGL objects:
 * convert() and check_file() run on any thread; a Store belongs to one thread.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::user_icons {

/// The largest source file read, and its largest side, so one decode holds at most 1 MB.
inline constexpr size_t kMaxSourceBytes = 512 * 1024;
inline constexpr uint32_t kMaxSourceSide = 512;
/// The long side of the cached mask: the largest MDI face an icon is drawn at.
inline constexpr uint32_t kIconSide = 128;
/// How many icons the folder offers; files past it in name order are listed, not used.
inline constexpr size_t kMaxIcons = 64;
/// The icon source prefix that names a user icon: `custom:<name>`.
inline constexpr std::string_view kSourcePrefix = "custom:";

enum class ImageFormat { Unknown, Png, Jpeg, Bmp };

/// The format @p head's magic bytes announce; the file extension never decides it.
ImageFormat sniff_format(const uint8_t* head, size_t size);
/// ".png", ".jpg" or ".bmp"; empty for Unknown.
const char* extension_for(ImageFormat format);
/// "image/png", "image/jpeg" or "image/bmp"; empty for Unknown.
const char* mime_type_for(ImageFormat format);

enum class Status {
    Ok,          ///< usable
    Missing,     ///< no such file, or not a regular file
    Unreadable,  ///< listed in the folder but its size or times cannot be read
    TooLarge,    ///< over kMaxSourceBytes
    TooManyPx,   ///< a side over kMaxSourceSide
    NotImage,    ///< not PNG, JPEG or BMP bytes
    Undecodable, ///< announced as an image but did not decode
    Blank,       ///< decoded to an empty mask: nothing would draw
    Duplicate,   ///< another file has the same icon name
    OverLimit,   ///< past the first kMaxIcons
    WriteFailed, ///< the cache file could not be written
};

/// A short reason word for @p status, as Web Setup answers it ("too_large", ...).
const char* status_reason(Status status);
/// The Status a status_reason() word names; Undecodable for any other text.
Status status_from_reason(std::string_view reason);

/// A name a user icon may have: 1 to 32 of `[a-z0-9_-]`, so it never forms a path.
bool is_valid_name(std::string_view name);
/// The icon name a folder file gives: its stem, lowercased, every other character `_`,
/// cut to 32. Empty for a dotfile or a file that is not .png, .jpg, .jpeg or .bmp.
std::string name_from_filename(std::string_view filename);
/// True for `custom:<valid name>`.
bool is_custom_source(std::string_view source);
/// `custom:<name>`.
std::string icon_source(std::string_view name);
/// The name in a `custom:` source; empty when @p source is not one.
std::string name_of(std::string_view source);

/// How a converted icon draws.
enum class IconStyle {
    Mono,  ///< an A8 mask: the icon takes its variant or color and follows the theme
    Color, ///< ARGB8888: the icon keeps its own colors
};

/// A pixel carries chroma when its strongest and weakest channels differ by at least this
/// much: above the color noise a grey JPEG or an anti-aliased edge leaves.
inline constexpr uint8_t kChromaMin = 48;
/// Only pixels at least this opaque count, so a colored fringe nobody sees decides nothing.
inline constexpr uint8_t kCountedAlphaMin = 128;
/// A picture keeps its colors when at least one in this many of its counted pixels carry
/// chroma (about 3%): a colored logo on a white ground does, a black glyph with a stray
/// tinted pixel does not.
inline constexpr uint32_t kColorShareDivisor = 32;

/// Color when the tight RGBA picture's counted pixels carry chroma, else Mono.
IconStyle classify(const uint8_t* rgba, uint32_t w, uint32_t h);

/// The style of a converted icon bin, read from its header: A8 is Mono, ARGB8888 is Color.
/// Empty when the file is missing or is neither.
std::optional<IconStyle> bin_style(const std::string& bin);

/// "mono" or "color", as Web Setup lists it.
const char* style_name(IconStyle style);

/// The A8 mask of a tight RGBA picture: its alpha when any pixel is not opaque, else its
/// inverted luminance, so dark ink on a light background is the glyph.
std::vector<uint8_t> mono_mask(const uint8_t* rgba, uint32_t w, uint32_t h);

/// The format @p path's first bytes announce; Unknown for a symlink, a FIFO, a device or
/// a file that cannot be read.
ImageFormat sniff_file(const std::string& path);

/// The whole of an icon file: Missing for a symlink, a FIFO, a device or no file, and
/// TooLarge (nothing read) over kMaxSourceBytes.
Status read_icon_file(const std::string& path, std::vector<uint8_t>& out);

/// Checks a file without decoding its pixels: size, magic bytes and declared dimensions.
/// Never follows a symlink. @p format receives the sniffed format when not null.
Status check_file(const std::string& path, ImageFormat* format = nullptr);

/// Decodes @p src_path, scales the long side to kIconSide and writes it to @p out_bin
/// (atomically): an ARGB8888 bin when classify() calls it Color, else an A8 bin of its
/// mono_mask(). Every check_file() refusal applies first.
Status convert(const std::string& src_path, const std::string& out_bin);

/// The cache key of a file: a hash of its size, mtime, change time and inode, so a replaced
/// or re-copied file is new.
/// Empty when the file cannot be stat'ed.
std::string cache_key(const std::string& path);
/// `<cache_dir>/<name>.<key>.bin`.
std::string cache_file(const std::string& cache_dir, std::string_view name, std::string_view key);
/// `<cache_dir>/<name>.<key>.failed`: why the file with that key is not an icon.
std::string failure_file(const std::string& cache_dir, std::string_view name, std::string_view key);

/// convert() into the cache for @p name and @p key, leaving a failure file when it fails,
/// and leaving one while it runs, so a decode that kills the process stays failed.
Status convert_once(const std::string& src_path, const std::string& cache_dir,
                    std::string_view name, std::string_view key);

/// One file in the icons folder.
struct Icon {
    std::string name;     ///< icon name (no prefix)
    std::string filename; ///< file name in the folder
    Status status = Status::Ok;
};

/**
 * @brief The icons folder: what it offers, and each icon's cache
 *
 * scan() reads the folder with stat calls only. cached_bin() converts on first use and
 * whenever the source's size or mtime changes. Not thread-safe: one owner thread.
 */
class Store {
  public:
    Store(std::string icons_dir, std::string cache_dir);

    /// Re-reads the folder: subfolders, dotfiles, symlinks and other extensions are
    /// skipped; duplicates resolve png, jpg, jpeg, bmp; files past kMaxIcons are listed
    /// as OverLimit; a file whose conversion failed keeps that status until it changes.
    /// Removes cache files no current source matches, and says whether it removed any.
    bool scan();

    /// Every listed file, by name. A conversion failure shows in its status.
    const std::vector<Icon>& icons() const {
        return icons_;
    }
    /// The names whose status is Ok.
    std::vector<std::string> usable_names() const;
    /// The entry named @p name, or null.
    const Icon* find(std::string_view name) const;

    /// The cached mask for @p name, converted now when missing or stale; empty when it
    /// cannot be had, and the entry's status says why.
    std::string cached_bin(std::string_view name);
    /// True unless @p name is usable and has no cache yet (cached_bin() would decode).
    bool is_converted(std::string_view name) const;
    /// The style of @p name's cache; empty while it is not converted or not usable.
    std::optional<IconStyle> style(std::string_view name) const;

    const std::string& icons_dir() const {
        return icons_dir_;
    }
    const std::string& cache_dir() const {
        return cache_dir_;
    }

  private:
    Icon* find_mut(std::string_view name);
    std::string icons_dir_;
    std::string cache_dir_;
    std::vector<Icon> icons_;
};

} // namespace helix::user_icons
