// SPDX-License-Identifier: GPL-3.0-or-later

#include "install_provenance.h"

#include "platform_info.h"

#include <fstream>
#include <string_view>
#include <sys/stat.h>

namespace helix::install_provenance {

namespace {

// Matches install_source_allowlist in scripts/lib/installer/printer_seed.sh.
constexpr const char* kInstallSources[] = {"helix-installer", "kiauh", "helper-script", "curl",
                                           "other"};

struct HostModRow {
    const char* id;
    const char* markers[8];
};

// The installer's firmware-mod markers, plus Rinkhals: those of
// detect_mod_flavor, detect_platform and detect_k1_firmware
// (scripts/lib/installer/platform.sh), the Forge-X chroot candidates of
// host_profile_probe() (scripts/lib/installer/host_profile.sh) and the PAXX
// hook and package of _refuse_if_firmware_managed()
// (scripts/lib/installer/main.sh). The precedence is this table's own:
// Forge-X comes first because its tree can coexist with the markers below it.
constexpr HostModRow kHostMods[] = {
    // Besides helix::forgex_mod_tree_present(), which detect_host_mod() asks first;
    // its shell copies are host_profile.sh's HOST_MOD_ROOT probe and the
    // launcher's heap-diag gate.
    {"forge_x",
     {"/opt/config/mod/.root", "/usr/data/.mod/.forge-x", "/data/.mod/.forge-x", nullptr}},
    {"zmod", {"/ZMOD", nullptr}},
    {"klipper_mod", {"/root/printer_software", "/mnt/data/.klipper_mod", nullptr}},
    {"cosmos", {"/usr/bin/update-cosmos", nullptr}},
    {"paxx", {"/oem/apps/helixscreen", "/etc/hooks/lmd.d/30-helixscreen.sh", nullptr}},
    {"simple_af", {"/usr/data/pellcorp", nullptr}},
    {"rinkhals", {"/useremain/rinkhals", nullptr}},
};

bool path_exists(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

} // namespace

const char* read_install_source(const std::string& config_dir) {
    std::ifstream file(config_dir + "/" + kMarkerFile);
    // Longer than any listed word, so an oversized marker never matches one.
    char buffer[32] = {};
    file.read(buffer, sizeof(buffer) - 1);
    std::string_view word(buffer, static_cast<size_t>(file.gcount()));
    word = word.substr(0, word.find_first_of("\r\n"));
    for (const char* source : kInstallSources) {
        if (word == source) {
            return source;
        }
    }
    return "unknown";
}

const char* detect_host_mod(const std::string& root) {
    for (const auto& mod : kHostMods) {
        if (std::string_view(mod.id) == "forge_x" &&
            helix::forgex_mod_tree_present(root.empty() ? "/" : root)) {
            return mod.id;
        }
        for (const char* const* marker = mod.markers; *marker != nullptr; ++marker) {
            if (path_exists(root + *marker)) {
                return mod.id;
            }
        }
    }
    return "none";
}

} // namespace helix::install_provenance
