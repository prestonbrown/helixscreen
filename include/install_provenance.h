// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>
#include <vector>

/**
 * @brief Which channel installed this copy, which firmware mod hosts it, and
 *        whether it is the install this host's service starts.
 *
 * The first two answers are always one word from a fixed list, so a corrupted or
 * hand-edited marker can never send free text into the opt-in telemetry, which
 * reads both. The host mod also chooses the firmware update provider
 * (src/update/firmware_update.cpp#current_host_facts).
 */
namespace helix::install_provenance {

/// Written by install.sh into the config dir, one allowlisted word.
constexpr const char* kMarkerFile = ".install_source";

/// The marker's channel, or "unknown" for a missing, empty or unlisted marker.
const char* read_install_source(const std::string& config_dir);

/// The firmware mod whose files sit under @p root, or "none".
const char* detect_host_mod(const std::string& root = "");

/// Whether @p dir is an installed tree: <dir>/bin/helix-screen is a regular file. A dev
/// build's root is the source checkout, which is not, and neither is a directory an
/// uninstall left behind.
bool is_install_tree(const std::string& dir);

/// Whether an /etc/init.d entry named @p name is a HelixScreen service definition: a
/// non-hidden name containing "helixscreen".
bool is_service_definition_name(std::string_view name);

/// The install roots this host's HelixScreen service definitions start, read under @p root:
/// the last WorkingDirectory= of the systemd unit /etc/systemd/system/helixscreen.service
/// (a drop-in under helixscreen.service.d/ is not read), and the first DAEMON_DIR=
/// assignment of every /etc/init.d entry is_service_definition_name() accepts
/// (scripts/lib/installer/service.sh writes both). Absolute paths only; a definition whose
/// value is still a template placeholder names nothing.
std::vector<std::string> service_install_roots(const std::string& root = "");

/// What the host's service definitions say about one install root.
enum class ServiceClaim {
    NamesThisTree,       ///< a definition starts this tree
    NamesAnotherInstall, ///< none starts it, and one starts another live install
    NamesNoInstall,      ///< no definition, or none that names a live install
};

/**
 * @brief What the service definitions under @p root say about @p install_root
 *
 * Shared state (the user config in printer_data, the rolling settings backups,
 * Moonraker's plugin link and service) belongs to the install the host's service
 * starts. Trees are compared as directories, so a link or a bind mount to the same tree
 * matches; a live install is one is_install_tree() accepts. An empty @p install_root
 * (the running tree could not be resolved) is NamesNoInstall, never a stranger's claim.
 */
ServiceClaim service_claim(const std::string& install_root, const std::string& root = "");

/**
 * @brief Whether @p install_root may act as the printer's installed HelixScreen
 *
 * True unless service_claim() is NamesAnotherInstall: a copy run from any other
 * directory (a deployed dev build beside the install, a source checkout) leaves the
 * printer's shared state alone. A host with no definition, or whose definitions name no
 * live install (a moved install, a firmware's own start script), answers true.
 */
bool is_printers_install(const std::string& install_root, const std::string& root = "");

} // namespace helix::install_provenance
