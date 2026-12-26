// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <optional>
#include <string>

namespace helix {

/// The app-store build this is, if any: the Android or iOS app, which runs in the
/// device's sandbox with no host of its own to manage.
enum class AppPlatform {
    Android,
    Ios,
};

/// This build's app platform (compile-time on real builds, overridable for tests);
/// nullopt for every build that runs on a host it manages (Pi, printer, desktop).
std::optional<AppPlatform> app_platform();

/// True in the Android app. For what only Android has: its navigation bar, its
/// system keyboard, Google Play updates.
bool is_android_platform();

/// True in an app-store build (Android or iOS): the OS owns the network, power,
/// storage paths and updates, there is no shell, and the printer is always
/// somewhere else on the network. The question for every such rule.
bool is_sandboxed_app_platform();

/// True when the OS refuses this app the local network, so no printer on the LAN can
/// answer: the Android app on API 37+, targeting 37+, without ACCESS_LOCAL_NETWORK.
/// Safe from any thread.
bool local_network_access_denied();

/// Set by the platform glue (the Android activity, through JNI) whenever the
/// permission's state may have changed. Safe from any thread.
void set_local_network_access_denied(bool denied);

/// True when this build may follow the Beta and Dev update channels. False in the iOS app,
/// which updates only through the App Store, where the stable release is all there is to
/// deliver: the update check follows Stable and the channel picker is hidden.
bool platform_update_channels_supported();

/// True when this screen can shut down or reboot the host it runs on (logind,
/// systemctl or busybox through SystemPower). False in an app-store build, where an
/// app cannot power off its phone, tablet or TV, and on the ESP32 panel. The
/// shutdown dialog then offers only the printer, whose Moonraker RPCs work from
/// any client. The single source of this rule; the
/// platform_screen_power_supported subject is seeded from it.
bool platform_screen_power_supported();

/// True when this build and platform can open the Host Terminal: a shell on a pty on
/// the machine HelixScreen runs on. Never in an app-store build, where an app has no
/// shell to offer, and never in a build without HELIX_HAS_HOST_TERMINAL. The single source of
/// this rule; the platform_host_terminal_supported subject is seeded from it.
bool platform_host_terminal_supported();

/// True when the printer's firmware supervises HelixScreen (prestonbrown/helixscreen#2154):
/// it owns the installed package and the host's Moonraker and Klipper configuration,
/// and installs whatever components HelixScreen's features need. HelixScreen then only
/// detects what is there and uses it: it never runs an installer, never writes a file
/// under Moonraker's config root, and never updates itself.
///
/// HELIX_FIRMWARE_MANAGED, exported by the firmware's launch hook, is the whole
/// contract: truthy turns it on, anything else or unset leaves it off. Where the package
/// lives is deliberately not part of it, since a firmware may move it at any time.
bool firmware_supervised();

/// Why a config write was refused under firmware_supervised(), for logs and errors.
inline constexpr const char* kFirmwareSupervisedConfigRefusal =
    "The printer's firmware manages its configuration";

/// True when this install's updates are owned by something other than HelixScreen
/// by DEFAULT, so the in-app updater must stay quiet unless explicitly turned on.
///
/// True under firmware_supervised(), and also when the board module recognises a
/// firmware's own package running (board::firmware_manages_updates), such as PAXX
/// Extended Firmware's pinned, sha256-verified tarball in /oem/apps/helixscreen on a
/// Snapmaker U1, so a firmware that does not export HELIX_FIRMWARE_MANAGED still never
/// has its package rewritten. A U1 on stock firmware, where our installer owns
/// /userdata/helixscreen, self-updates.
///
/// The single source of this rule; updates_externally_managed() consults it for the
/// default and an explicit HELIX_DISABLE_AUTO_UPDATES (either direction) still wins,
/// which is how a dev box force-enables self-update.
bool platform_defaults_to_external_updates();

/// True when HelixScreen runs ON the printer it drives, rather than beside it.
///
/// Every printer-embedded package is cross-built with its own HELIX_PLATFORM_* define,
/// and on all of them Moonraker is reachable at 127.0.0.1 because it is the same box.
/// A desktop or Pi build has no such guarantee: the printer is somewhere else on the
/// network and the user genuinely has to say where.
///
/// The single source of this rule. Consumers ask the capability question rather than
/// testing platform macros of their own, so adding a printer means editing this one
/// function. Currently used by the first-run wizard to decide whether asking for a
/// Moonraker address is a real question or a wasted step.
bool is_printer_embedded();

/// Which FlashForge mod's filesystem tree the environment carries. A tree
/// fact, not a board fact: an AD5X and a Creator 5 both carry FlashForge's
/// /usr/prog.
enum class FlashForgeModTree {
    None,   ///< no FlashForge mod tree (Pi, dev box, K1)
    Zmod,   ///< the /ZMOD marker file or FlashForge's /usr/prog dir
    ForgeX, ///< a reachable Forge-X mod git tree, whatever else the chroot carries
};

/// True when a Forge-X mod git tree is reachable: /opt/config/mod (in-chroot) or
/// /usr/data/config/mod (host-side) holding its descriptor, .shell/common.sh
/// (upstream, the AD5M) or .shell/platform.sh (the AD5X fork). The one C++
/// definition of the rule; scripts/lib/installer/host_profile.sh and
/// scripts/helix-launcher.sh carry the shell copies. Resolves under `probe_root`.
bool forgex_mod_tree_present(const std::string& probe_root = "/");

/// Probes the mod tree: Forge-X when its mod git tree is reachable
/// (/opt/config/mod in-chroot, /usr/data/config/mod host-side, proven by
/// .shell/platform.sh or upstream's .shell/common.sh), checked first because a Forge-X chroot can
/// also carry /usr/prog; otherwise ZMOD (the /ZMOD marker file or FlashForge's /usr/prog dir). Same
/// rule as the launcher's heap-diag gate (scripts/helix-launcher.sh); the two test suites pin both
/// to one truth table. All probes resolve under `probe_root` (default "/") so tests can feed a fake
/// layout without touching the real root filesystem. stat-only; never opens anything. One platform
/// key can serve a K1 and both FlashForge firmware populations, so the tree is what tells three
/// filesystem layouts apart in a diagnostic.
FlashForgeModTree flashforge_mod_tree(const std::string& probe_root = "/");

/// "none", "ZMOD" or "Forge-X".
const char* flashforge_mod_tree_name(FlashForgeModTree tree);

/// True when a firmware mod keeps this printer's moonraker.conf in its own git tree,
/// where an edit marks the tree modified and blocks the mod's own updates; the one
/// Moonraker file ours to edit is then the mod's user include, user.moonraker.conf
/// (the installer's find_moonraker_conf answer on a mod host).
bool firmware_mod_owns_moonraker_conf(const std::string& probe_root = "/");

/// True when a firmware mod owns HelixScreen's install tree and updates it in
/// place, so an update never leaves the previous version beside the new one.
bool firmware_mod_owns_install_tree(const std::string& probe_root = "/");

/// The three FlashForge boards the unified MIPS payload ships on. Answered by
/// flashforge_machine_id() below.
enum class FlashForgeMachine {
    Ad5x,
    Creator5,
    Creator5Pro,
};

/// The board a FlashForge MIPS firmware names for itself, from the one of two
/// places it is written that this process can reach: the `MACHINE=` line of the
/// stock /usr/prog/app_startup.sh on the host, or — inside the Z-Mod chroot,
/// whose prepare.sh bind-mounts only /usr/prog/config — the first word of
/// `VERSION_CODENAME` in the chroot's os-release (start.sh writes
/// `VERSION_CODENAME="<MACHINE> <version>"` on every boot). Whole-value match:
/// Creator5 is a prefix of Creator5Pro. The same rule the installer's
/// ff_machine_id() applies (scripts/lib/installer/platform.sh) — keep the two
/// and their tests in step.
///
/// nullopt when neither source carries a recognized value (a Creality K1
/// carries neither shape), so the caller keeps its own fallback. All probes
/// resolve under `probe_root` (default "/") for tests.
std::optional<FlashForgeMachine> flashforge_machine_id(const std::string& probe_root = "/");

/// True when the host runs OpenCentauri COSMOS, the Centauri Carbon firmware, from either
/// of its own files: the executable `/usr/bin/update-cosmos` (the installer's
/// detect_platform() rule, scripts/lib/installer/platform.sh) or its config
/// `/etc/klipper/config/cosmos.conf`, so a release that renames or drops the update tool
/// still reads as COSMOS. The AD5M and the Centauri Carbon share the armv7 binary, the CPU
/// and the kernel version, and this is what tells them apart. Probes resolve under
/// `probe_root` (default "/").
bool elegoo_cosmos_host(const std::string& probe_root = "/");

/// True when the host has the Centauri Carbon's `/user-resource` partition, which
/// HelixScreen's own install lives on. Weaker evidence than elegoo_cosmos_host(): a
/// directory of that name proves less than a firmware's own files, so board resolution
/// ranks it below the AD5M's markers. Resolves under `probe_root` (default "/").
bool centauri_carbon_partition_present(const std::string& probe_root = "/");

/// True when an entry of the host's device tree `compatible` list contains @p soc
/// ("sun50iw10" matches "arm,sun50iw10p1"). False on a host without a device tree. Boards
/// of different makers share a SoC, so this narrows a board and never names one alone.
/// Resolves under `probe_root` (default "/").
bool device_tree_soc_is(const std::string& soc, const std::string& probe_root = "/");

/// True when the host's device tree `model` string contains @p name ("Centauri Carbon 2").
/// False on a host without a device tree. Resolves under `probe_root` (default "/").
bool device_tree_model_contains(const std::string& name, const std::string& probe_root = "/");

/// The printer-database spelling of a board ("FlashForge Creator 5 Pro"), the
/// same names ad5x_board_name() prints in the installer.
const char* flashforge_machine_display_name(FlashForgeMachine machine);

/// Test helper: override the app platform. nullopt restores the compile-time answer.
void set_app_platform_override(std::optional<AppPlatform> platform);

/// Test helper: 1 forces the Android app, 0 a host build, -1 the compile-time answer.
void set_platform_override(int override_value);

/// Test helper: override the printer-embedded answer. Pass -1 to reset to the
/// compile-time platform answer.
void set_printer_embedded_override(int override_value);

/// Test helper: override the external-updates default. Pass -1 to reset to the
/// compile-time platform answer.
void set_external_updates_default_override(int override_value);

/// Test helper: override firmware_supervised(). Pass -1 to read the
/// HELIX_FIRMWARE_MANAGED environment flag again.
void set_firmware_supervised_override(int override_value);

/// Short human-readable host arch line for the About screen and debug bundles.
/// Format: "<kernel-arch> · <N>-bit userspace" — surfaces the common
/// "aarch64 kernel + 32-bit userspace" Pi configuration without coercing the
/// user to migrate.
std::string host_arch_string();

} // namespace helix
