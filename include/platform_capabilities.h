// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file platform_capabilities.h
 * @brief Hardware capability detection for adaptive UI rendering
 *
 * Detects system hardware metrics (RAM, CPU cores) and classifies the platform
 * into tiers that determine which UI features are available. This enables
 * graceful degradation on resource-constrained embedded systems.
 *
 * Usage:
 * @code
 *   auto caps = PlatformCapabilities::detect();
 *   if (caps.tier == PlatformTier::EMBEDDED) {
 *       // Keep to what the smallest tier can afford
 *   }
 * @endcode
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/**
 * @brief Platform capability tiers
 *
 * Tiers determine which UI features are available based on hardware constraints.
 * Classification is based on RAM and CPU core count.
 */
enum class PlatformTier {
    /**
     * EMBEDDED: Very constrained hardware
     * - RAM < 512MB OR single core (or none detected)
     * - Charts capped at 50 points, no animations
     * - Examples: AD5M printer, older SBCs
     */
    EMBEDDED,

    /**
     * BASIC: Mid-range embedded hardware
     * - Not EMBEDDED, and RAM 512-767 MB OR 2-3 cores
     * - Simplified charts (50 points), no animations
     * - Examples: 512 MB boards, 2-3 core boards
     */
    BASIC,

    /**
     * STANDARD: Modern capable hardware
     * - RAM >= 768 MB AND 4+ cores
     * - Full charts (200 points) with animations
     * - Examples: Raspberry Pi 3B (1 GB) and 4/5, desktop
     */
    STANDARD
};

/**
 * @brief CPU information extracted from /proc/cpuinfo
 */
struct CpuInfo {
    int core_count = 0;    ///< Number of logical CPU cores
    float bogomips = 0.0f; ///< BogoMIPS value (approximate speed indicator)
    /// Every core reported is one of Arm's in-order efficiency designs (Cortex-A5,
    /// A7, A35, A53, A55, A510, A520), read from "CPU implementer" and "CPU part".
    /// False when any core is another design or no core names one (x86, MIPS).
    bool efficiency_cores_only = false;
    /// The cores are not all one design (big.LITTLE and the like): two cores name a different
    /// implementer or part.
    bool mixed_cores = false;
    /// On mixed cores, the processor numbers of the cores that are not in-order efficiency
    /// designs, when every core is an Arm design and both kinds are present; empty otherwise,
    /// including mixed cores whose faster kind cannot be told from their parts.
    std::vector<int> fast_cpus;
    /// Human-readable CPU name. Which key carries it is architecture-specific
    /// ("model name" on x86, "Hardware" on ARM, "cpu model" on MIPS), so the
    /// parser tries each; "" when none of them appears.
    std::string model;
};

/**
 * @brief Platform hardware capabilities
 *
 * Contains detected hardware metrics and derived capability flags.
 * Use detect() for runtime detection or from_metrics() for testing.
 */
struct PlatformCapabilities {
    // Detected hardware metrics

    size_t total_ram_mb = 0;            ///< Total RAM in MB from /proc/meminfo
    int cpu_cores = 0;                  ///< Number of CPU cores from /proc/cpuinfo
    float bogomips = 0.0f;              ///< BogoMIPS value (speed indicator)
    bool efficiency_cores_only = false; ///< CpuInfo::efficiency_cores_only
    bool mixed_cores = false;           ///< CpuInfo::mixed_cores
    std::vector<int> fast_cpus;         ///< CpuInfo::fast_cpus

    // Derived capabilities

    PlatformTier tier = PlatformTier::EMBEDDED; ///< Classified tier
    bool supports_animations = false;           ///< Can render smooth animations

    // Tier thresholds (static constexpr for configuration)

    /// RAM below this threshold = EMBEDDED tier
    static constexpr size_t kEmbeddedRamThresholdMb = 512;

    /// RAM at or above this threshold (with enough cores) = STANDARD tier
    static constexpr size_t kStandardRamThresholdMb = 768;

    /// Minimum cores for STANDARD tier (with enough RAM)
    static constexpr int kStandardCpuCoresMin = 4;

    /// Max chart points for STANDARD tier
    static constexpr size_t kStandardChartPoints = 200;

    /// Max chart points for BASIC tier
    static constexpr size_t kBasicChartPoints = 50;

    // Factory methods

    /**
     * @brief Detect platform capabilities from system
     *
     * Reads /proc/meminfo and /proc/cpuinfo to detect hardware metrics,
     * then classifies the platform tier.
     *
     * @return PlatformCapabilities with detected values
     * @note macOS reads the same metrics through sysctl. A system without /proc
     *       reads zeros and classifies as EMBEDDED.
     */
    static PlatformCapabilities detect();

    /// detect() once per process, for callers that ask often: the hardware does not change
    /// while the app runs.
    static const PlatformCapabilities& cached();

    /**
     * @brief Capabilities from the contents of /proc/meminfo and /proc/cpuinfo
     *
     * What detect() does on Linux once it has read the two files. Either string
     * may be empty, which leaves its metrics at zero.
     */
    static PlatformCapabilities detect_from(const std::string& meminfo, const std::string& cpuinfo);

    /**
     * @brief Create capabilities from explicit metrics (for testing)
     *
     * @param ram_mb Total RAM in megabytes
     * @param cores Number of CPU cores
     * @param bogomips BogoMIPS value
     * @return PlatformCapabilities with derived capabilities
     */
    static PlatformCapabilities from_metrics(size_t ram_mb, int cores, float bogomips);
};

// Parsing functions

/**
 * @brief Parse total RAM from /proc/meminfo content
 *
 * Extracts the MemTotal value and converts to megabytes.
 *
 * @param content Full content of /proc/meminfo
 * @return Total RAM in MB, or 0 if parsing fails
 */
size_t parse_meminfo_total_mb(const std::string& content);

/**
 * @brief Read one "<Key>: <N> kB" line out of /proc/meminfo content
 *
 * @param content Full content of /proc/meminfo
 * @param key     Field name without the colon, e.g. "MemTotal", "MemAvailable"
 * @return The value in kB, or 0 when the key is absent or unparseable
 */
uint64_t parse_meminfo_kb(const std::string& content, const std::string& key);

/// parse_meminfo_kb(), telling an absent or unparseable key (nullopt) from a real 0.
std::optional<uint64_t> find_meminfo_kb(const std::string& content, const std::string& key);

/**
 * @brief Parse CPU information from /proc/cpuinfo content
 *
 * Counts processor entries and extracts BogoMIPS/MHz values.
 *
 * @param content Full content of /proc/cpuinfo
 * @return CpuInfo with detected values
 */
CpuInfo parse_cpuinfo(const std::string& content);

/**
 * @brief Whether this tier can afford style effects that cost a redraw per use
 *
 * The one rule for each such effect: a pressed widget's scale-down renders
 * through a TRANSFORM layer on every press, and a scrollbar restyled while
 * scrolling redraws the whole scroller when a drag starts and stops. The
 * limited tiers go without both.
 */
bool full_style_effects_allowed(PlatformTier tier);

/**
 * @brief Convert PlatformTier to string representation
 *
 * @param tier Platform tier
 * @return Lowercase string: "embedded", "basic", or "standard"
 */
std::string platform_tier_to_string(PlatformTier tier);

} // namespace helix
