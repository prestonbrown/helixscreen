// SPDX-License-Identifier: GPL-3.0-or-later

#include "install_provenance.h"

#include "platform_info.h"

#include <algorithm>
#include <dirent.h>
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
    /// A probe asked before the markers, given the root the markers are read under.
    bool (*probe)(const std::string& root) = nullptr;
};

// The installer's firmware-mod markers, plus Rinkhals: those of
// detect_mod_flavor, detect_platform and detect_k1_firmware
// (scripts/lib/installer/platform.sh), the Forge-X chroot candidates of
// host_profile_probe() (scripts/lib/installer/host_profile.sh) and the PAXX
// hook and package of _refuse_if_firmware_managed()
// (scripts/lib/installer/main.sh). The precedence is this table's own:
// Forge-X comes first because its tree can coexist with the markers below it.
constexpr HostModRow kHostMods[] = {
    // The probe's shell copies are host_profile.sh's HOST_MOD_ROOT probe and the
    // launcher's heap-diag gate.
    {"forge_x",
     {"/opt/config/mod/.root", "/usr/data/.mod/.forge-x", "/data/.mod/.forge-x", nullptr},
     helix::forgex_mod_tree_present},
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

// The unit the installer writes (SERVICE_NAME in scripts/install-dev.sh).
constexpr const char* kSystemdUnit = "/etc/systemd/system/helixscreen.service";
constexpr const char* kInitDir = "/etc/init.d";

// A definition is read only this far; the unit and the init script are a few KB.
constexpr size_t kMaxDefinitionLines = 2000;

std::string_view trim(std::string_view text) {
    const size_t first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) {
        return {};
    }
    const size_t last = text.find_last_not_of(" \t\r");
    return text.substr(first, last - first + 1);
}

// The value of a shell assignment's right-hand side: a double-quoted word with
// its backslash escapes undone, a single-quoted word, or a bare word up to
// whitespace or a comment.
std::string shell_word(std::string_view text) {
    std::string value;
    if (!text.empty() && text[0] == '"') {
        for (size_t i = 1; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                ++i;
            }
            value.push_back(text[i]);
        }
        return value;
    }
    if (!text.empty() && text[0] == '\'') {
        const size_t end = text.find('\'', 1);
        return std::string(text.substr(1, end == std::string_view::npos ? end : end - 1));
    }
    const size_t end = text.find_first_of(" \t#;");
    return std::string(text.substr(0, end));
}

// The value @p key assigns in @p path: the first assignment, or the last when
// @p last_wins (a systemd unit, where a later assignment replaces an earlier one).
std::string definition_value(const std::string& path, std::string_view key, bool last_wins) {
    std::ifstream file(path);
    std::string line;
    std::string value;
    for (size_t n = 0; n < kMaxDefinitionLines && std::getline(file, line); ++n) {
        const std::string_view view = trim(line);
        if (view.substr(0, key.size()) == key) {
            value = shell_word(view.substr(key.size()));
            if (!last_wins) {
                break;
            }
        }
    }
    return value;
}

bool same_directory(const std::string& a, const std::string& b) {
    struct stat sa {};
    struct stat sb {};
    return ::stat(a.c_str(), &sa) == 0 && ::stat(b.c_str(), &sb) == 0 && S_ISDIR(sa.st_mode) &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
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
        if (mod.probe != nullptr && mod.probe(root.empty() ? "/" : root)) {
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

bool is_install_tree(const std::string& dir) {
    struct stat st {};
    return !dir.empty() && ::stat((dir + "/bin/helix-screen").c_str(), &st) == 0 &&
           S_ISREG(st.st_mode);
}

bool is_service_definition_name(std::string_view name) {
    return !name.empty() && name[0] != '.' && name.find("helixscreen") != std::string_view::npos;
}

std::vector<std::string> service_install_roots(const std::string& root) {
    std::vector<std::string> roots;
    const auto add = [&roots](std::string dir) {
        if (!dir.empty() && dir[0] == '/') {
            roots.push_back(std::move(dir));
        }
    };
    add(definition_value(root + kSystemdUnit, "WorkingDirectory=", true));

    const std::string init_dir = root + kInitDir;
    if (DIR* dir = ::opendir(init_dir.c_str())) {
        std::vector<std::string> names;
        while (const dirent* entry = ::readdir(dir)) {
            if (is_service_definition_name(entry->d_name)) {
                names.emplace_back(entry->d_name);
            }
        }
        ::closedir(dir);
        std::sort(names.begin(), names.end());
        for (const std::string& name : names) {
            add(definition_value(init_dir + "/" + name, "DAEMON_DIR=", false));
        }
    }
    return roots;
}

ServiceClaim service_claim(const std::string& install_root, const std::string& root) {
    if (install_root.empty()) {
        return ServiceClaim::NamesNoInstall;
    }
    bool other_live = false;
    for (const std::string& dir : service_install_roots(root)) {
        const std::string on_host = root + dir;
        if (same_directory(on_host, install_root)) {
            return ServiceClaim::NamesThisTree;
        }
        other_live = other_live || is_install_tree(on_host);
    }
    return other_live ? ServiceClaim::NamesAnotherInstall : ServiceClaim::NamesNoInstall;
}

bool is_printers_install(const std::string& install_root, const std::string& root) {
    return service_claim(install_root, root) != ServiceClaim::NamesAnotherInstall;
}

} // namespace helix::install_provenance
