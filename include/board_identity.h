// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform_capabilities.h"

#include <optional>
#include <string>

namespace helix::board {

/// Which printer board this process runs on, or Generic when it drives a printer
/// somewhere else. The unified `mips` and `armv7` builds each serve several boards, so
/// the platform key alone cannot answer it; resolve() adds the runtime probe.
enum class Board {
    Generic, ///< Drives a printer somewhere else: Pi, x86, desktop, Android, K-Touch
    Ad5m,    ///< Adventurer 5M and 5M Pro, one board
    Ad5x,
    Creator5,
    Creator5Pro,
    K1, ///< K1, K1C, K1 Max
    K2, ///< K2, K2 Pro, K2 Plus
    Cc1,
    Cc2,         ///< Centauri Carbon 2; the open-frame Centauri 2 runs the same image
    FlsunV400,   ///< The V400's Speeder Pad
    SnapmakerU1, ///< Keep last: kBoardCount is derived from it.
};

inline constexpr int kBoardCount = static_cast<int>(Board::SnapmakerU1) + 1;

/// One row per board. Small per-board facts live here; capability modules that own
/// large per-board data (touch fits, panel geometry, cache paths) key their own
/// tables on Board.
struct Info {
    Board board;
    const char* key;          ///< "creator5-pro": logs, bundles, crash reports
    const char* display_name; ///< printer-database spelling; "" for Generic
    /// The per-board release asset this board installs from, or nullptr. Two boards may
    /// share one: the Centauri Carbon 2 and the V400 run the Centauri Carbon's package.
    const char* legacy_release_asset;
    bool local_camera_probe_safe;            ///< discovery may probe loopback camera endpoints
    bool has_jz_pwm_piezo;                   ///< a piezo driven through the Ingenic PWM device
    bool reduced_effects;                    ///< decorative animation is too heavy for the SoC
    bool firmware_dims_backlight_after_boot; ///< stock firmware undoes our brightness
    /// The directory a firmware package manager installs HelixScreen into, one
    /// subdirectory per version, or nullptr when no firmware ships it.
    const char* firmware_package_dir;
    /// Where our own installer puts HelixScreen on this board, or nullptr.
    const char* installer_root;
    /// A piezo on the board's sysfs PWM controller that the kernel leaves unexported, so
    /// the PWM sound backend exports the channel itself and probes it without a named
    /// channel. Only where the buzzer is known to sit there: on other boards that
    /// controller can drive something else entirely (the Centauri Carbon's backlight).
    bool sysfs_pwm_buzzer;
    /// No DHCP client follows a Wi-Fi join the firmware's own scripts did not make, so
    /// when HelixScreen drives wpa_supplicant itself it also starts the board's DHCP
    /// client for the interface it joined.
    bool app_starts_wifi_dhcp;
    /// No G-code preview is downloaded, indexed or drawn while a print holds the machine,
    /// whichever render mode is picked. On a K1C, double-precision multiplies return wrong
    /// results, about a thousand times more often while the other core parses G-code for
    /// a preview, and Klipper's step generator beside that parser computes wrong steps and
    /// can stop with "Invalid sequence" (prestonbrown/helixscreen#2366).
    bool preview_waits_for_print;
    /// The board may redraw at its panel's rate while someone touches it (frame_pacing.h),
    /// if its display and core count allow it. Off for the K1, where busy cores can end a
    /// print (prestonbrown/helixscreen#2366), for the Centauri Carbon, where drawing a
    /// scrolled frame takes most of a 60 Hz period, and for boards nobody has measured.
    bool fast_redraw_while_touched;
    /// The print screen may show the live camera while the print runs on this very board.
    /// Decoding video takes processor time beside Klipper, so a board gets it once its
    /// cost during a print is measured. Generic is decided by print_camera_allowed().
    bool camera_beside_print;
};

/// What decided a resolve(): the strongest signal that named the board.
enum class Evidence {
    PlatformKey,           ///< the key alone names the board (or no board: Generic)
    CosmosHost,            ///< an OpenCentauri COSMOS host
    CosmosHostAndModel,    ///< a COSMOS host whose device tree names the Centauri Carbon 2
    Ad5mFirmware,          ///< an AD5M firmware's tree
    UserResourcePartition, ///< the Centauri Carbon's /user-resource partition
    UserResourceAndSoc,    ///< /user-resource on the V400's SoC
    Package,               ///< no board marker; the installed package names the board
    None,                  ///< armv7 with no marker and no package: Generic
    FlashForgeMachineId,   ///< mips: the FlashForge machine id
    FlashForgeModTree,     ///< mips: a mod tree with no machine id (Forge-X chroot)
    NoFlashForgeTree,      ///< mips: no FlashForge tree at all, so a K1
};

struct Resolution {
    Board board;
    Evidence evidence;
};

/// Short stable name of @p evidence for logs and bundles ("update-cosmos", "AD5M markers",
/// "/user-resource", "package", "generic", ...).
const char* evidence_name(Evidence evidence);

/// resolve() with the evidence that decided it; same arguments and rules.
Resolution resolve_with_evidence(const std::string& platform_key,
                                 const std::string& probe_root = "/",
                                 const std::string& package_asset = "");

/// The board a build with platform key @p platform_key is on. "ad5m", "ad5x", "k1", "k2",
/// "cc1" and "snapmaker-u1" map to their board with no filesystem access, and every other
/// key except "mips" and "armv7" is Generic. For "mips" the FlashForge machine id names
/// Ad5x, Creator5 or Creator5Pro; otherwise a FlashForge mod tree without a machine id (the
/// Forge-X chroot) is an Ad5x; otherwise the board is a K1. For "armv7", strongest evidence
/// first: an OpenCentauri COSMOS host (elegoo_cosmos_host) is a Cc2 when its device tree model
/// names one and a Cc1 otherwise, a host with an AD5M
/// firmware's tree (FlashForge stock, ZMOD, Forge-X, Klipper Mod) an Ad5m, a host with only
/// the Centauri Carbon's /user-resource partition a Cc1, or a FlsunV400 when its device tree
/// names the V400's SoC (the Sonic Pad has that SoC too, without the partition); a host with none
/// is the board whose package @p package_asset names (the install's release_info.json asset_name),
/// and Generic when that names none. A package never overrides a board's own evidence: the AD5M
/// package on a COSMOS host is a Cc1, with a warning. Probes resolve under @p probe_root.
Board resolve(const std::string& platform_key, const std::string& probe_root = "/",
              const std::string& package_asset = "");

/// The first board whose per-board package @p asset_name ("helixscreen-cc1.zip") is for a
/// @p platform_key build, or nullopt when the build is not packaged per board or the name is
/// none of its boards' packages.
std::optional<Board> board_for_package_asset(const std::string& platform_key,
                                             const std::string& asset_name);

/// The asset_name in @p install_root's release_info.json, the package the install came
/// from; empty when the file is missing, unreadable or names none.
std::string installed_package_asset(const std::string& install_root);

/// resolve(platform::current_key(), "/", the running install's package asset), computed
/// once and logged once at INFO with the evidence that decided it. The cached value never changes
/// after the first call; the override below is the only thing that can shadow it.
Board current();

/// The row for @p board. Every Board has one.
// The parentheses stop the ESP32 spdlog shim's info() macro expanding this declarator.
const Info&(info)(Board board);

inline const Info& current_info() {
    return info(current());
}

/// Whether the print screen may show the live camera on @p board while it also runs the
/// printer: the board's camera_beside_print, and for Generic a Raspberry Pi 3B, 4 or 5
/// (@p dt_model, the device tree's model) of the STANDARD tier (@p tier). Other hosts are
/// unmeasured.
bool print_camera_allowed(Board board, const std::string& dt_model, PlatformTier tier);

/// True when @p board's firmware owns the HelixScreen install that is running, so the
/// in-app updater must leave it alone. Decided under @p probe_root, failing toward
/// "managed" because self-updating a firmware's package is the worse mistake:
///  - no firmware_package_dir, or that directory absent: false;
///  - @p running_exe is the same file (device and inode) as `<version dir>/bin/helix-screen`
///    in ANY subdirectory of it, `latest` included: true. Identity rather than a path,
///    because a firmware can launch the package through a bind mount over another path;
///  - otherwise true unless @p running_exe resolves inside installer_root, so an exe that
///    cannot be stat'd or resolved counts as the firmware's.
bool firmware_manages_updates(Board board, const std::string& running_exe = "/proc/self/exe",
                              const std::string& probe_root = "/");

/// The version directory of @p board's firmware package that @p running_exe runs from:
/// the subdirectory of firmware_package_dir whose `bin/helix-screen` is the same file
/// (device and inode) as @p running_exe, so a launch through a bind mount over another
/// path still names it. A link to it (`latest`) wins over the directory itself: the
/// firmware re-points the link at each package version it installs, so a path through
/// it outlives the version directory an upgrade deletes. nullopt
/// when the board has no firmware package or @p running_exe is not one of its binaries.
/// Paths probe under @p probe_root and come back with it prefixed.
std::optional<std::string> firmware_package_root(Board board,
                                                 const std::string& running_exe = "/proc/self/exe",
                                                 const std::string& probe_root = "/");

/// The install tree the running binary belongs to: resolve_data_root_from_exe(@p running_exe)
/// when the binary's own path leads to one, otherwise current()'s firmware_package_root for
/// @p running_exe when that is a valid data root. A firmware can launch the package binary
/// through a bind mount over another path, which names no install tree. Every caller that
/// needs "where is my install" asks this, never /proc/self/exe's directory. Empty when
/// neither finds one; the package directory is probed under @p probe_root.
std::string resolve_install_root(const std::string& running_exe,
                                 const std::string& probe_root = "/");

/// Test-only, main-thread-only: make current() answer @p board until reset with
/// std::nullopt. HelixTestFixture::reset_all() resets it.
void set_current_override(std::optional<Board> board);

} // namespace helix::board
