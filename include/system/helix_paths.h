// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

/**
 * @file helix_paths.h
 * @brief Shared filesystem-path primitives.
 */

namespace helix::paths {

/**
 * @brief Cheap, side-effect-free writability check.
 *
 * True when access(dir, W_OK) succeeds. Returns false for empty or nonexistent
 * directories (access() fails).
 */
bool is_writable_dir(const std::string& dir);

/**
 * @brief 64-bit-safe available space in bytes for the filesystem holding `dir`.
 *
 * statvfs, then (uint64_t)f_bavail * (uint64_t)f_frsize with explicit 64-bit
 * casts, the same arithmetic as src/diagnostics/log_path_probe.cpp. The casts
 * matter: on 32-bit platforms (pi32/armhf, MIPS32) the native product wraps for
 * filesystems > ~4 GiB. Returns 0 on statvfs failure. ESP32 has no statvfs
 * (newlib), so there it reports a fixed 64 MiB.
 */
std::uint64_t available_space(const std::string& dir);

/**
 * @brief Does `dir` live on a RAM-backed filesystem (tmpfs/ramfs)?
 *
 * Bytes written to tmpfs are memory, not storage, and on a box without swap
 * they cannot be reclaimed at all. A cache that lands there spends the same
 * budget the app is trying to protect, so callers that size a cache or pick a
 * spill location need to tell the two apart.
 *
 * Stats the path itself, so a directory reached through symlinks is classified
 * by the filesystem it actually resolves to. Returns false when the path cannot
 * be stat'd and on platforms with no tmpfs concept: the answer gates a warning,
 * and a warning invented from a failed syscall is noise.
 */
bool is_ram_backed(const std::string& dir);

/**
 * @brief Robust probe: is `dir` writable AND does it have enough free space?
 *
 * Creates a UNIQUELY-named temp file inside `dir`
 * (".helix_write_test.<pid>.<thread-id-hash>.<counter>", unique per process, per
 * thread, and per call so concurrent same-process probes of the same dir never
 * collide), writes a byte, then removes it.
 *
 * Returns false if `dir` is empty, does not exist, has less than
 * @p min_free_bytes free, or cannot be written. When @p min_free_bytes == 0 the
 * space check is skipped. Does NOT create `dir` itself: the caller uses
 * ensure_dir() first if needed.
 */
bool probe_writable(const std::string& dir, std::uint64_t min_free_bytes = 0);

/**
 * @brief First candidate directory that is writable, or "" if none qualify.
 *
 * Does NOT create directories: candidates must already exist. Backs
 * app_get_runtime_dir()'s /tmp-then-cache fallback on ProtectSystem=strict
 * devices where /tmp is read-only.
 */
std::string first_writable_dir(const std::vector<std::string>& candidates,
                               std::uint64_t min_free_bytes = 0);

/**
 * @brief create_directories(path) and verify the result is a directory.
 *
 * True when @p path is a directory afterwards, including when it already was;
 * false when any level cannot be created or is not a directory.
 */
bool ensure_dir(const std::string& path);

/**
 * @brief Deepest ancestor of @p path that exists as a directory, or "".
 *
 * @p path itself counts: when it is already a directory the answer is @p path.
 */
std::string deepest_existing_dir(const std::string& path);

/**
 * @brief Could ensure_dir(@p path) succeed, WITHOUT finding out by doing it?
 *
 * Asking with ensure_dir() makes the question mutating: asking where something
 * would live creates it there, so a caller that only wants the path (a
 * stale-vs-live classifier, a diagnostic, a predicate over a directory it is
 * not about to write to) would leave a directory tree behind as the price of
 * asking.
 *
 * Answers by walking to the deepest existing ancestor and testing
 * is_writable_dir() on it. Callers that then intend to write should still
 * check ensure_dir()'s result: this predicate cannot see a race, a quota, or
 * ENOSPC, and is a filter for candidates, not a guarantee.
 */
bool can_create_dir(const std::string& path);

/**
 * @brief Sanitized $HOME, or "" when unusable.
 *
 * Returns $HOME only when it is non-empty, absolute (starts with '/') and free
 * of control characters. sanitize_home in app_constants.h answers "/tmp" where
 * this answers "", so the /tmp fallback is left to the caller (see
 * logging_init.cpp / app_constants.h).
 */
std::string home();

/**
 * @brief Ordered cache-base candidates: $XDG_CACHE_HOME (if set and non-empty),
 *        then home()+"/.cache" (if home is usable). May be empty.
 *
 * Base directories only: callers append "/helix/<subdir>" and try each in
 * order. Returning BOTH (rather than just the first) preserves the two-step
 * fallback in get_helix_cache_dir (`src/settings/helix_cache_dir.cpp#get_helix_cache_dir`,
 * steps 4 and 5 of its cascade): if the XDG dir can't be created, callers
 * still fall through to $HOME/.cache before the next step.
 */
std::vector<std::string> xdg_cache_bases();

/**
 * @brief $XDG_DATA_HOME if set and non-empty, else home()+"/.local/share",
 *        else "".
 *
 * logging_init.cpp get_xdg_data_home() wraps this and adds the "/tmp" last
 * resort; that policy stays at the call site.
 */
std::string xdg_data_home();

/**
 * @brief dirname without POSIX dirname(3) (which mutates its argument).
 *
 * Strips trailing slashes (keeping a lone "/"), returns "." for a bare filename
 * or empty input, "/" for a root-level path, else the leading portion.
 */
std::string dirname(const std::string& path);

/**
 * @brief @p path with a leading "~" or "~/" replaced by @p home, as Python's
 *        Path.expanduser() reads it for the current user (Moonraker's config does)
 *
 * Unchanged when @p home is empty or the path starts with anything else, a
 * "~user" or "$HOME" among them: Moonraker expands neither for its own user.
 */
std::string expand_home(const std::string& path, const std::string& home);

/**
 * @brief Strip trailing slashes but keep a lone "/".
 *
 * Collapses every trailing slash, not just one. Empty input returns "".
 */
std::string strip_trailing_slash(const std::string& path);

/**
 * @brief The file a tmp-file-plus-rename save of @p path must replace.
 *
 * rename(2) onto a symlink replaces the link rather than writing through it.
 * The installer symlinks user files out of the install dir into printer_data,
 * and that link is all that keeps them alive when Moonraker's update rmtree()s
 * the install dir. So a save resolves the link first and renames onto its target.
 *
 * A dangling link resolves to the file it names, so the save re-creates that
 * file and the link survives. Returns @p path unchanged when it is not a
 * symlink, or when the link's destination directory does not exist.
 *
 * text_io::write_file_atomic() applies this itself, so every atomic save writes
 * through a link (#2085).
 */
std::string write_target(const std::string& path);

} // namespace helix::paths
