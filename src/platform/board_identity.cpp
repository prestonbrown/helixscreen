// SPDX-License-Identifier: GPL-3.0-or-later
#include "board_identity.h"

#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "helix_fs.h"
#include "json_utils.h"
#include "platform_info.h"
#include "platform_table.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <sys/stat.h>
#include <unistd.h>

#include "hv/json.hpp"

namespace helix::board {

namespace {

// Row order is enumerator order; info() relies on it and the static_assert below
// keeps the table the size of the enum.
//                        key             display_name                 legacy   cam    jz     fx dim
//                        fw-pkg   installer-root   sysfs-pwm-buzzer   app-wifi-dhcp
//                        preview-waits   fast-redraw   camera-beside-print
constexpr std::array<Info, kBoardCount> kRows = {{
    {Board::Generic, "generic", "", nullptr, true, false, false, false, nullptr, nullptr, false,
     false, false, true, true},
    {Board::Ad5m, "ad5m", "FlashForge Adventurer 5M", "ad5m", false, false, false, true, nullptr,
     nullptr, true, true, false, false, false},
    {Board::Ad5x, "ad5x", "FlashForge Adventurer 5X", "ad5x", false, true, false, true, nullptr,
     nullptr, false, false, false, false, false},
    {Board::Creator5, "creator5", "FlashForge Creator 5", nullptr, false, true, false, true,
     nullptr, nullptr, false, false, false, false, false},
    {Board::Creator5Pro, "creator5-pro", "FlashForge Creator 5 Pro", nullptr, false, true, false,
     true, nullptr, nullptr, false, false, false, false, false},
    {Board::K1, "k1", "Creality K1", "k1", true, false, false, false, nullptr, nullptr, false,
     false, true, false, false},
    {Board::K2, "k2", "Creality K2", nullptr, true, false, true, false, nullptr, nullptr, false,
     false, false, false, false},
    {Board::Cc1, "cc1", "Elegoo Centauri Carbon", "cc1", true, false, false, false, nullptr,
     nullptr, false, false, false, false, false},
    {Board::Cc2, "cc2", "Elegoo Centauri Carbon 2", "cc1", true, false, false, false, nullptr,
     nullptr, false, false, false, false, false},
    {Board::FlsunV400, "flsun-v400", "FLSUN V400", "cc1", true, false, false, false, nullptr,
     nullptr, false, false, false, false, false},
    // PAXX Extended Firmware's extended-pkg unpacks HelixScreen into a versioned dir under
    // /oem/apps/helixscreen and points `latest` at it; its lmd hook bind-mounts that
    // binary over /usr/bin/gui. On stock firmware our installer owns /userdata/helixscreen.
    {Board::SnapmakerU1, "snapmaker-u1", "Snapmaker U1", nullptr, true, false, false, false,
     "/oem/apps/helixscreen", "/userdata/helixscreen", false, false, false, true, false},
}};

/// Device tree models fast enough for video beside a print. 640x480 video takes 13% of
/// one core on a Pi 4 and up to 25% on a Pi 3B; the Pi 5 is faster than both.
constexpr std::array<const char*, 5> kPrintCameraModels = {
    "Raspberry Pi 3 Model B", "Raspberry Pi 4", "Raspberry Pi 5", "Raspberry Pi Compute Module 4",
    "Raspberry Pi Compute Module 5"};

constexpr bool rows_follow_enum_order() {
    for (int i = 0; i < kBoardCount; ++i) {
        if (static_cast<int>(kRows[static_cast<std::size_t>(i)].board) != i ||
            kRows[static_cast<std::size_t>(i)].key == nullptr)
            return false;
    }
    return true;
}
static_assert(rows_follow_enum_order(), "every Board needs a row, in enumerator order");

std::optional<Board> s_override;

/// The Allwinner A133/R818 in the V400's Speeder Pad. The Centauri Carbon's R528 is a
/// sun8iw20.
constexpr const char* kFlsunV400Soc = "sun50iw10";

/// The device tree model COSMOS gives the Centauri Carbon 2 and the open-frame Centauri 2,
/// which run one image.
constexpr const char* kCentauriCarbon2Model = "Centauri Carbon 2";

/// @p abs_path under @p probe_root ("/" or empty probes the real path).
std::string rooted(const std::string& probe_root, const char* abs_path) {
    std::string root = probe_root;
    while (!root.empty() && root.back() == '/')
        root.pop_back();
    return root + abs_path;
}

/// Positive evidence of one of the AD5M's firmwares on an armv7 host: a FlashForge
/// tree (stock /usr/prog, the /ZMOD marker, a Forge-X mod tree, Forge-X's overlay
/// root) or Klipper Mod's (/root/printer_software up to v00.05, /mnt/data/.klipper_mod
/// after). The installer's detect_mod_flavor() reads the same markers
/// (scripts/lib/installer/platform.sh).
bool ad5m_firmware_present(const std::string& probe_root) {
    if (flashforge_mod_tree(probe_root) != FlashForgeModTree::None)
        return true;
    for (const char* dir :
         {"/opt/config/mod/.root", "/root/printer_software", "/mnt/data/.klipper_mod"}) {
        if (helix::fs::is_directory(rooted(probe_root, dir)))
            return true;
    }
    return false;
}

} // namespace

std::optional<Board> board_for_package_asset(const std::string& platform_key,
                                             const std::string& asset_name) {
    if (!platform::packages_per_board(platform_key) || asset_name.empty())
        return std::nullopt;
    for (int i = 0; i < kBoardCount; ++i) {
        const auto board = static_cast<Board>(i);
        const std::string key = platform::package_asset_key(platform_key, board);
        if (!key.empty() && asset_name == "helixscreen-" + key + ".zip")
            return board;
    }
    return std::nullopt;
}

std::string installed_package_asset(const std::string& install_root) {
    if (install_root.empty())
        return {};
    const auto text = helix::text_io::read_file(install_root + "/release_info.json", 64 * 1024);
    if (!text)
        return {};
    const nlohmann::json j = nlohmann::json::parse(*text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object())
        return {};
    return helix::json_util::safe_string(j, "asset_name", "");
}

Resolution resolve_with_evidence(const std::string& platform_key, const std::string& probe_root,
                                 const std::string& package_asset) {
    if (platform_key == "ad5m")
        return {Board::Ad5m, Evidence::PlatformKey};
    if (platform_key == "ad5x")
        return {Board::Ad5x, Evidence::PlatformKey};
    if (platform_key == "k1")
        return {Board::K1, Evidence::PlatformKey};
    if (platform_key == "k2")
        return {Board::K2, Evidence::PlatformKey};
    if (platform_key == "cc1")
        return {Board::Cc1, Evidence::PlatformKey};
    if (platform_key == "snapmaker-u1")
        return {Board::SnapmakerU1, Evidence::PlatformKey};
    if (platform_key == "armv7") {
        // Each board needs its own positive signal. A host that shows neither is
        // Generic: no PWM buzzer probe, no board panel table, no rollback and no
        // update package, rather than one board's hardware handling on the other.
        const auto packaged = board_for_package_asset(platform_key, package_asset);
        std::optional<Resolution> found;
        // Ranked by strength: COSMOS's own files, then the AD5M firmwares' trees, then
        // the Centauri Carbon's partition, which a stray directory could fake.
        if (elegoo_cosmos_host(probe_root))
            found = device_tree_model_contains(kCentauriCarbon2Model, probe_root)
                        ? Resolution{Board::Cc2, Evidence::CosmosHostAndModel}
                        : Resolution{Board::Cc1, Evidence::CosmosHost};
        else if (ad5m_firmware_present(probe_root))
            found = Resolution{Board::Ad5m, Evidence::Ad5mFirmware};
        else if (centauri_carbon_partition_present(probe_root))
            found = device_tree_soc_is(kFlsunV400Soc, probe_root)
                        ? Resolution{Board::FlsunV400, Evidence::UserResourceAndSoc}
                        : Resolution{Board::Cc1, Evidence::UserResourcePartition};
        if (found) {
            if (packaged &&
                package_asset != "helixscreen-" +
                                     platform::package_asset_key(platform_key, found->board) +
                                     ".zip")
                spdlog::warn("[board] {} package installed on a host that shows a {}; "
                             "running as the {}",
                             info(*packaged).key, info(found->board).key, info(found->board).key);
            return *found;
        }
        if (packaged) {
            spdlog::warn("[board] armv7 host under '{}' shows neither board's markers; "
                         "running as the {} its package {} is for",
                         probe_root, info(*packaged).key, package_asset);
            return {*packaged, Evidence::Package};
        }
        spdlog::warn(
            "[board] armv7 host under '{}' shows no board: no executable "
            "/usr/bin/update-cosmos, cosmos.conf or /user-resource (Centauri Carbon, FLSUN V400), "
            "no FlashForge, ZMOD, Forge-X or Klipper Mod tree (AD5M), and no package "
            "names one ('{}'); running as a generic host",
            probe_root, package_asset);
        return {Board::Generic, Evidence::None};
    }
    if (platform_key != "mips")
        return {Board::Generic, Evidence::PlatformKey};

    if (const auto machine = flashforge_machine_id(probe_root)) {
        switch (*machine) {
        case FlashForgeMachine::Ad5x:
            return {Board::Ad5x, Evidence::FlashForgeMachineId};
        case FlashForgeMachine::Creator5:
            return {Board::Creator5, Evidence::FlashForgeMachineId};
        case FlashForgeMachine::Creator5Pro:
            return {Board::Creator5Pro, Evidence::FlashForgeMachineId};
        }
    }
    // The Forge-X chroot carries no machine id but is always an AD5X; a MIPS host with
    // no FlashForge tree at all is a K1.
    if (flashforge_mod_tree(probe_root) != FlashForgeModTree::None)
        return {Board::Ad5x, Evidence::FlashForgeModTree};
    return {Board::K1, Evidence::NoFlashForgeTree};
}

Board resolve(const std::string& platform_key, const std::string& probe_root,
              const std::string& package_asset) {
    return resolve_with_evidence(platform_key, probe_root, package_asset).board;
}

const char* evidence_name(Evidence evidence) {
    switch (evidence) {
    case Evidence::PlatformKey:
        return "platform key";
    case Evidence::CosmosHost:
        return "update-cosmos";
    case Evidence::CosmosHostAndModel:
        return "update-cosmos + model";
    case Evidence::Ad5mFirmware:
        return "AD5M markers";
    case Evidence::UserResourcePartition:
        return "/user-resource";
    case Evidence::UserResourceAndSoc:
        return "/user-resource + SoC";
    case Evidence::Package:
        return "package";
    case Evidence::None:
        return "generic";
    case Evidence::FlashForgeMachineId:
        return "FlashForge machine id"; // i18n: do not translate - log evidence name
    case Evidence::FlashForgeModTree:
        return "FlashForge mod tree"; // i18n: do not translate - log evidence name
    case Evidence::NoFlashForgeTree:
        return "no FlashForge tree"; // i18n: do not translate - log evidence name
    }
    return "unknown";
}

Board current() {
    if (s_override)
        return *s_override;
    static const Board cached = [] {
        const std::string key = platform::current_key();
        std::string package;
        if (platform::packages_per_board(key)) {
            // The real path, not app_get_install_root(), which resolves through
            // this module: only platforms that ship a package per board reach
            // here, and a device install has no symlinked build/.
            if (const auto exe = helix::fs::read_symlink("/proc/self/exe"))
                package = installed_package_asset(resolve_data_root_from_exe(*exe));
        }
        const Resolution r = resolve_with_evidence(key, "/", package);
        spdlog::info("[board] platform '{}' resolved to board '{}' by {}", key, info(r.board).key,
                     evidence_name(r.evidence));
        return r.board;
    }();
    return cached;
}

// The parentheses stop the ESP32 spdlog shim's info() macro expanding this declarator.
bool print_camera_allowed(Board board, const std::string& dt_model, PlatformTier tier) {
    if (!info(board).camera_beside_print) {
        return false;
    }
    if (board != Board::Generic) {
        return true;
    }
    return tier == PlatformTier::STANDARD &&
           std::any_of(kPrintCameraModels.begin(), kPrintCameraModels.end(),
                       [&](const char* model) { return dt_model.rfind(model, 0) == 0; });
}

const Info&(info)(Board board) {
    return kRows[static_cast<std::size_t>(board)];
}

namespace {

bool same_file(const struct ::stat& a, const std::string& path) {
    struct ::stat b {};
    return ::stat(path.c_str(), &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

} // namespace

std::optional<std::string> firmware_package_root(Board board, const std::string& running_exe,
                                                 const std::string& probe_root) {
    const Info& row = info(board);
    if (row.firmware_package_dir == nullptr)
        return std::nullopt;
    struct ::stat exe_st {};
    if (::stat(running_exe.c_str(), &exe_st) != 0)
        return std::nullopt;
    const auto entries = helix::fs::list_dir(rooted(probe_root, row.firmware_package_dir));
    if (!entries)
        return std::nullopt;
    std::optional<std::string> real_dir;
    for (const auto& entry : *entries) {
        if (!entry.is_dir || !same_file(exe_st, entry.path + "/bin/helix-screen"))
            continue;
        if (helix::fs::is_symlink(entry.path))
            return entry.path;
        if (!real_dir)
            real_dir = entry.path;
    }
    return real_dir;
}

std::string resolve_install_root(const std::string& running_exe, const std::string& probe_root) {
    std::string root = resolve_data_root_from_exe(running_exe);
    if (!root.empty() || running_exe.empty()) {
        return root;
    }
    const auto package = firmware_package_root(current(), running_exe, probe_root);
    if (package && is_valid_data_root(*package)) {
        return *package;
    }
    return {};
}

// install.sh and the HelixPrint plugin ask a wider question before they act
// (scripts/lib/installer/main.sh#_refuse_if_firmware_managed,
// moonraker-plugin/helix_signal_migration.py#paxx_runs_helixscreen): whether the
// firmware's lmd hook binds its package at all. They differ from this rule only
// where our install runs while the firmware also binds its package (gui switched to
// helixscreen after our install): this offers the update and install.sh refuses it,
// which changes nothing.
bool firmware_manages_updates(Board board, const std::string& running_exe,
                              const std::string& probe_root) {
    const Info& row = info(board);
    if (row.firmware_package_dir == nullptr)
        return false;
    const std::string package_dir = rooted(probe_root, row.firmware_package_dir);
    if (!helix::fs::is_directory(package_dir))
        return false;

    if (firmware_package_root(board, running_exe, probe_root))
        return true;

    if (row.installer_root == nullptr)
        return true;
    const auto exe = helix::fs::canonical(running_exe);
    const auto ours = helix::fs::canonical(rooted(probe_root, row.installer_root));
    return !(exe && ours && exe->compare(0, ours->size() + 1, *ours + "/") == 0);
}

void set_current_override(std::optional<Board> board) {
    s_override = board;
}

} // namespace helix::board
