// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#if defined(__linux__)
#include <features.h> // defines __GLIBC__ / __UCLIBC__ whatever was included first
#endif

// glibc keeps freed memory in its arenas until asked to return it; musl, bionic,
// newlib (ESP-IDF) and uClibc have no malloc_trim().
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#define HELIX_HAS_MALLOC_TRIM 1
#else
#define HELIX_HAS_MALLOC_TRIM 0
#endif

// glibc ptmalloc introspection. mallinfo2() (glibc 2.33+) returns size_t
// fields; mallinfo() (older glibc) returns ints that wrap above 2 GB, which is
// fine on the small-RAM devices we are actually chasing.
#if defined(__GLIBC__)
#if defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 33)
#define HELIX_HAS_MALLINFO2 1
#else
#define HELIX_HAS_MALLINFO 1
#endif
#endif

namespace helix {

/// Quiet time after the last overlay close before the heap is trimmed: long
/// enough for the closed overlay's deferred deletes to have run.
constexpr uint32_t kHeapTrimSettleMs = 3000;
/// Floor between two heap trims, so rapid open/close never walks the arenas
/// more often than this.
constexpr uint32_t kHeapTrimMinIntervalMs = 30000;
/// Free arena bytes at or above which the periodic check (MemoryMonitor's 30 s
/// sample) has something to return. A trim releases the pages of free chunks
/// and leaves the chunks, so the allocator's free byte count never drops after
/// one: the periodic check trims again once the free space stands this much
/// above its lowest reading since the last trim, or once the RSS has risen
/// this much (see should_trim_heap_periodically).
///
/// From the Nov 14-28 2026 memory snapshots (63,644 carrying
/// malloc_fordblks_kb): a healthy boot's free arena is small, a per-boot median
/// of 4.4 MB on Pi-class hosts (p90 29.5 MB) and a p99 under 4 MB on the AD5M
/// and CC1. Boots that reach 32 MB mostly stay above it for hours (365 of the
/// 456 that reach it sit there for at least three hourly snapshots) with median
/// maxima of 47-117 MB: stranded, not a working pool. 16 MB would trim a fifth
/// of all boots; 64 MB leaves 5% of boots holding 32-64 MB for hours.
constexpr size_t kHeapTrimFreeThresholdBytes = 32u * 1024 * 1024;
/// The same threshold on a constrained board (MemoryInfo::is_constrained_device).
/// Its whole free arena stays under 4 MB at p99, so 32 MB never trims there,
/// and a trim costs 0.2-0.7 ms on a CC1's Cortex-A7 while returning up to
/// ~0.9 MB of pages the kernel would otherwise reclaim from Klipper.
constexpr size_t kHeapTrimFreeThresholdConstrainedBytes = 1u * 1024 * 1024;
/// Longest the periodic check goes without reading the allocator when the RSS
/// gives it no reason to (see heap_read_due).
constexpr uint32_t kHeapTrimReadBackstopMs = 5 * 60 * 1000;

/// Whether this libc can return freed heap to the OS on request.
constexpr bool heap_trim_supported() {
    return HELIX_HAS_MALLOC_TRIM != 0;
}

/**
 * @brief Whether a heap trim may run at @p now_ms (an lv_tick_get() value).
 *
 * Always when none has run (@p last_trim_ms empty), otherwise only once
 * kHeapTrimMinIntervalMs has passed since the last one. Tick arithmetic wraps,
 * so a trim just before the 32-bit tick rolls over still holds the floor.
 */
bool heap_trim_due(uint32_t now_ms, std::optional<uint32_t> last_trim_ms);

/**
 * @brief The allocator's free bytes (mallinfo fordblks, summed over arenas).
 *
 * Walks every free chunk under each arena's lock, so it is not free: let
 * heap_read_due() say when it is worth reading.
 * @return nullopt where the libc has no mallinfo.
 */
std::optional<size_t> allocator_free_bytes();

/**
 * @brief What the periodic heap check remembers between samples.
 *
 * Owned by one thread; nothing in it is synchronized.
 */
struct HeapTrimState {
    std::optional<uint32_t> last_trim_ms; ///< when the last periodic trim ran
    std::optional<size_t> lowest_free;    ///< lowest allocator free bytes since then
    bool rss_rise_pending = false;        ///< an RSS rise no trim has answered yet
};

/// Why heap_read_due() answered: whether the allocator is worth reading now.
enum class HeapReadReason {
    kNotDue,   ///< the RSS has not risen and the backstop has not elapsed
    kRssRose,  ///< the RSS rose by the trim threshold above its low
    kBackstop, ///< kHeapTrimReadBackstopMs elapsed (or nothing has been read yet)
};

/**
 * @brief Decide the periodic heap check: trim now, or not.
 *
 * @param free_bytes allocator_free_bytes(); nothing to trim when unreadable.
 * @param now_ms Any millisecond counter that wraps at 2^32 (heap_trim_due).
 * @param reason What heap_read_due() answered for this read.
 * @param threshold_bytes The device's trim threshold
 *        (MemoryThresholds::heap_trim_free_bytes).
 *
 * Nothing to trim while unreadable or below @p threshold_bytes. A
 * reading below the threshold also forgets the last trim and any pending RSS
 * rise: free space that fell that low was allocated again, and is a new rise
 * when it comes back. Otherwise a trim is due, once kHeapTrimMinIntervalMs
 * has passed, when either:
 * - the read came from an RSS rise (@p reason kRssRose). A spike that reuses
 *   chunks an earlier trim released faults their pages back in between two
 *   samples, so the RSS climbs while the free count reads as it did at that
 *   trim; or
 * - the free space stands @p threshold_bytes above its lowest reading
 *   since the last trim (free space that drops and returns to its old level
 *   is stranded again, its pages faulted back in on the way down).
 * A sample blocked by the floor is not consumed: the low, and an RSS rise,
 * carry to the first sample after the floor. Records the trim in @p state
 * when it answers true.
 */
bool should_trim_heap_periodically(HeapTrimState& state, std::optional<size_t> free_bytes,
                                   uint32_t now_ms, HeapReadReason reason,
                                   size_t threshold_bytes = kHeapTrimFreeThresholdBytes);

/**
 * @brief What the periodic heap check keeps to decide when reading the
 * allocator is worth its walk.
 *
 * Owned by one thread; nothing in it is synchronized.
 */
struct HeapReadGate {
    std::optional<uint32_t> last_read_ms; ///< when the allocator was last read
    std::optional<size_t> lowest_rss_kb;  ///< lowest RSS in kB since that read
};

/**
 * @brief Whether the periodic heap check should read the allocator now.
 *
 * The RSS is already in hand at each sample, and no page can be stranded
 * before the RSS has risen by @p threshold_bytes above its lowest
 * reading since the last read. So the allocator is read then, or once
 * kHeapTrimReadBackstopMs has passed without such a rise (memory released
 * elsewhere can hide stranded heap behind a flat RSS). Records the read in
 * @p gate unless it answers kNotDue. A rise wins over the backstop when both
 * hold, since a rise is what should_trim_heap_periodically() acts on.
 */
HeapReadReason heap_read_due(HeapReadGate& gate, size_t rss_kb, uint32_t now_ms,
                             size_t threshold_bytes = kHeapTrimFreeThresholdBytes);

/**
 * @brief Return the allocator's free pages to the OS (glibc malloc_trim(0)).
 *
 * Blocking: it walks every arena under its lock, so call it off the UI thread.
 * Logs RSS before and after with the time it took, naming @p reason in that
 * line when given (the caller's trigger, so a log tells the trims apart).
 * @return false where the libc has no trim (see heap_trim_supported()).
 */
bool release_free_heap(const char* reason = nullptr);

/**
 * @brief Read current memory stats (cross-platform: Linux + macOS)
 * @param rss_kb Output: Resident Set Size in KB
 * @param hwm_kb Output: High Water Mark (peak RSS) in KB
 * @return true if successful
 */
bool read_memory_stats(int64_t& rss_kb, int64_t& hwm_kb);

/// Open file descriptors of this process (entries in /proc/self/fd). nullopt off Linux or
/// when /proc is unreadable.
std::optional<int> read_open_fd_count();

/// Threads of this process (`Threads:` in /proc/self/status). nullopt off Linux or when
/// /proc is unreadable.
std::optional<int> read_thread_count();

/**
 * @brief Read private dirty memory (Linux only)
 * @param private_dirty_kb Output: Private dirty pages in KB
 * @return true if successful (always false on macOS)
 */
bool read_private_dirty(int64_t& private_dirty_kb);

/**
 * @brief Aggregated memory breakdown from /proc/self/smaps_rollup
 *
 * Provides cheap per-process memory categorization without per-VMA cost.
 * Useful for understanding what's consuming memory in production.
 */
struct SmapsRollup {
    int64_t rss_kb = 0;
    int64_t pss_kb = 0;
    int64_t private_dirty_kb = 0;
    int64_t private_clean_kb = 0;
    int64_t shared_clean_kb = 0;
    int64_t shared_dirty_kb = 0;
    int64_t swap_kb = 0;
    int64_t swap_pss_kb = 0;
};

/**
 * @brief Read aggregated smaps data from /proc/self/smaps_rollup (Linux only)
 * @param rollup Output: all memory breakdown fields
 * @return true if successful (always false on macOS)
 */
bool read_smaps_rollup(SmapsRollup& rollup);

// ============================================================================
// System memory info (for resource management decisions)
// ============================================================================

/**
 * @brief System memory information
 */
struct MemoryInfo {
    size_t total_kb = 0;     ///< Total system memory in KB
    size_t available_kb = 0; ///< Available memory in KB (free + buffers/cache)
    size_t free_kb = 0;      ///< Strictly free memory in KB
    size_t swap_free_kb = 0; ///< Unused swap in KB

    // RAM tier thresholds (total system RAM).
    //
    // Boundaries are set BELOW the nominal DRAM size to account for firmware-
    // reserved memory (kernel, CMA, framebuffer): a board with N MB physical
    // reports ~5-15% less as usable total. Without this headroom a 512MB device
    // (AD5X reports ~470MB) would mis-classify as "normal" and inherit the tight
    // 3MB/5min growth threshold meant for 256-512MB boards, spuriously warning
    // on the one-time 3D viewer load at print start.
    static constexpr size_t kTierConstrainedKb =
        256 * 1024; ///< < 256MB usable = constrained (AD5M, K1C)
    static constexpr size_t kTierNormalKb =
        448 * 1024; ///< 256-448MB usable = normal; >=448MB (512MB-class, e.g. AD5X) = good
    static constexpr size_t kTierLowRamKb =
        2ULL * 1024 * 1024; ///< <= 2GB = low-RAM tier (usually co-hosts Klipper)

    /// Check if available memory is low (< 64MB available right now)
    bool is_low_memory() const {
        return available_kb < 64 * 1024;
    }

    /// Device tier: constrained (< 256MB total) - AD5M, embedded
    bool is_constrained_device() const {
        return total_kb < kTierConstrainedKb;
    }

    /// Device tier: normal (256-448MB usable) - Pi 3, low-end Pi 4
    bool is_normal_device() const {
        return total_kb >= kTierConstrainedKb && total_kb < kTierNormalKb;
    }

    /// Device tier: good (>= 448MB usable) - 512MB-class (AD5X), Desktop, Pi 4 2GB+
    bool is_good_device() const {
        return total_kb >= kTierNormalKb;
    }

    /// Low-RAM tier (total RAM <= 2GB): these boards usually co-host Klipper
    /// and Moonraker, so memory decisions take a smaller share of what is left.
    bool is_low_ram_device() const {
        return total_kb > 0 && total_kb <= kTierLowRamKb;
    }

    /// Get total memory in MB
    size_t total_mb() const {
        return total_kb / 1024;
    }

    /// Get available memory in MB
    size_t available_mb() const {
        return available_kb / 1024;
    }

    /// What a new allocation can still get: available RAM plus unused swap, in MB
    size_t headroom_mb() const {
        return (available_kb + swap_free_kb) / 1024;
    }
};

/**
 * @brief Get current system memory information
 *
 * On Linux, reads from /proc/meminfo.
 * On macOS, uses mach APIs (returns zeros for available - use RSS instead).
 *
 * @return MemoryInfo struct with current memory status
 */
MemoryInfo get_system_memory_info();

// Below this total RAM, warn before resonance/input-shaper calibration: klippy
// buffers accelerometer samples and runs an FFT that overcommits tiny hosts
// (e.g. the 128 MB Elegoo CC1) into swap thrash, surfacing as klippy
// "Timer Too Close" errors. Threshold chosen by the maintainer (200 MB).
inline constexpr size_t kResonanceLowRamWarnMb = 200;

// Klipper's resonance analysis child needs about 45-50 MB on armv7. Below this
// headroom the kernel OOM-kills it and klippy wedges until a host-side restart
// or power cycle, so the check is refused rather than warned. Measured: an AD5M
// with 74 MB headroom survived; a CC1 with 25-30 MB did not. Headroom, not
// total RAM, decides it: the AD5M has less RAM than the CC1 but has swap.
inline constexpr size_t kResonanceMinHeadroomMb = 64;

enum class ResonanceMemory {
    OK,     ///< enough memory; start without asking
    WARN,   ///< small board; ask before starting
    REFUSE, ///< the analysis would be OOM-killed and wedge klippy
};

/// Decide whether a resonance sweep (input shaper, belt tension) may start on
/// this host. Unreadable memory info (total 0) never blocks.
inline ResonanceMemory resonance_memory_check(const MemoryInfo& mem) {
    if (mem.total_kb == 0) {
        return ResonanceMemory::OK;
    }
    if (mem.headroom_mb() < kResonanceMinHeadroomMb) {
        return ResonanceMemory::REFUSE;
    }
    if (mem.total_mb() < kResonanceLowRamWarnMb) {
        return ResonanceMemory::WARN;
    }
    return ResonanceMemory::OK;
}

/**
 * @brief Memory thresholds for G-code 3D rendering decisions
 */
struct GCodeMemoryLimits {
    /// Minimum available RAM (KB) to even attempt 3D rendering
    static constexpr size_t kMinAvailableKb = 48 * 1024; // 48MB

    /// Maximum G-code file size (bytes) for 3D rendering on constrained devices
    static constexpr size_t kMaxFileSizeConstrained = 2 * 1024 * 1024; // 2MB

    /// Maximum G-code file size (bytes) for 3D rendering on normal devices
    static constexpr size_t kMaxFileSizeNormal = 20 * 1024 * 1024; // 20MB

    /// Memory expansion factor (file size -> parsed geometry size estimate)
    static constexpr size_t kExpansionFactor = 15;
};

/**
 * @brief Check if G-code 3D rendering is safe for a given file
 *
 * Uses heuristics based on file size and available RAM.
 * G-code parsing expands ~10-20x in memory for geometry data.
 *
 * @param file_size_bytes Size of the G-code file in bytes
 * @return true if rendering is likely safe, false if thumbnail-only recommended
 */
bool is_gcode_3d_render_safe(size_t file_size_bytes);

/**
 * @brief Check if G-code 2D streaming rendering is safe for a given file
 *
 * 2D streaming mode uses layer-on-demand loading with an LRU cache, so memory
 * requirements are much lower than 3D mode. It needs RAM for:
 * - Layer index: one gcode::StreamingLayerEntry per layer (estimate 1 layer
 *   per 500 bytes of G-code)
 * - LRU cache: the budget GCodeStreamingController gives this RAM tier
 * - Ghost preview buffer: display_width * display_height * 4 bytes (ARGB8888)
 * - Safety margin: 3MB for other allocations
 * - The file itself, when the G-code cache directory is RAM-backed: bytes on
 *   tmpfs/ramfs are memory, so a "stream to disk" download spends the same
 *   budget the render needs
 *
 * This is safe for much larger files than is_gcode_3d_render_safe().
 * Reads display dimensions from LVGL and the cache location from the cache
 * cascade at runtime.
 *
 * @param file_size_bytes Size of the G-code file in bytes
 * @return true if 2D streaming rendering is safe, false if thumbnail-only recommended
 */
bool is_gcode_2d_streaming_safe(size_t file_size_bytes);

/**
 * @brief Implementation of 2D streaming memory check (for unit testing)
 *
 * This is the testable implementation that takes all dependencies as parameters.
 * The public is_gcode_2d_streaming_safe() calls this with real values.
 *
 * @param file_size_bytes Size of the G-code file in bytes
 * @param available_kb Available system memory in KB
 * @param total_kb Total system memory in KB (picks the layer-cache budget tier)
 * @param display_width Display width in pixels (for ghost buffer calculation)
 * @param display_height Display height in pixels (for ghost buffer calculation)
 * @param cache_dir_is_ram_backed True when the downloaded file lands on
 *        tmpfs/ramfs, where it costs memory rather than storage
 * @return true if 2D streaming rendering is safe
 */
bool is_gcode_2d_streaming_safe_impl(size_t file_size_bytes, size_t available_kb, size_t total_kb,
                                     int display_width, int display_height,
                                     bool cache_dir_is_ram_backed);

// ============================================================================
// OOM priority
// ============================================================================

/**
 * @brief Parse the HELIX_OOM_SCORE_ADJ contract exported by helix-launcher.sh.
 *
 * @param value Raw environment value; may be nullptr.
 * @param out   Receives the adjustment, clamped to the kernel's [-1000, 1000].
 * @return true when @p out was set, false when the value is absent, empty,
 *         non-numeric, has trailing garbage, or is "0" — the documented
 *         spelling for "leave this process alone".
 */
bool parse_oom_score_adj(const char* value, int& out);

/**
 * @brief Write an oom_score_adj value to @p path (for unit testing).
 * @return true when the write succeeded.
 *
 * Raising the value is unprivileged. Lowering it below the inherited value
 * requires CAP_SYS_RESOURCE and fails as a normal user, which is why the
 * launcher only ever hands us a positive number.
 */
bool write_oom_score_adj(int adj, const char* path);

/**
 * @brief Apply HELIX_OOM_SCORE_ADJ to this process.
 * @return true when an adjustment was written.
 *
 * No-op when the variable is unset or "0". helix-launcher.sh exports it only
 * when Klipper is co-hosted, and exports rather than applies it because
 * oom_score_adj is inherited across fork and preserved across exec: setting it
 * in the launcher would also mark helix-watchdog, and killing the watchdog is
 * what stops helix-screen from coming back.
 */
bool apply_oom_score_adj_from_env();

} // namespace helix
