# HelixScreen Installation System

Developer guide for the HelixScreen installer infrastructure: modular shell scripts, platform detection, KIAUH integration, Moonraker updater, and the bats test suite.

**User-facing install instructions**: See the project README for quick-start installation commands.

---

## Architecture Overview

The installer is a **modular POSIX shell system** with library modules (in `scripts/lib/installer/`) that get bundled into monolithic scripts for end-user distribution. All shell code targets `/bin/sh` for maximum compatibility, including BusyBox on embedded platforms (AD5M, K1).

```
scripts/
  install-dev.sh              # Development installer (sources modules at runtime)
  install.sh                  # Stub: fetches the released bundle and runs it (old links keep working)
  bundle-installer.sh         # Generates build/installer/install.sh from modules (make installer)
  bundle-uninstaller.sh       # Generates build/installer/uninstall.sh from modules
  helix-launcher.sh           # Runtime launcher with watchdog supervision
  lib/installer/              # the modules (ls shows all; subset below)
    main.sh                   # Orchestrator: arg parsing, install flow, KIAUH call
    common.sh                 # Logging, colors, error handler, process killing
    host_profile.sh           # Mod-host probe + mod-owned path guard (see the payload-contract section)
    platform.sh               # Platform/firmware detection, install paths, tmp dir
    permissions.sh             # Root/sudo checks
    requirements.sh            # Pre-flight: commands, deps, disk space, init system
    forgex.sh                  # ForgeX-specific: display config, screen.sh patching
    competing_uis.sh           # Stop GuppyScreen, KlipperScreen, Xorg, stock UI
    desktop.sh                 # x86 desktop vs kiosk flavour; per-user desktop install/uninstall
    release.sh                 # Download from R2 CDN/GitHub, extract, validate arch
    signature.sh               # Check each channel manifest's signature with helix-verify (RELEASE_SIGNING.md)
    service.sh                 # systemd/SysV service install, platform hooks
    moonraker.sh               # Moonraker update_manager configuration
    klipper_include.sh         # Klipper config include management
    printer_seed.sh            # Seed default printer config
    audio.sh                   # Audio device setup
    camera.sh                  # Camera setup, and the shared nginx edit helpers
    remote_screen.sh           # nginx route for the built-in screen server
    recovery.sh                # Recovery/rollback support
    uninstall.sh               # Uninstall, clean, re-enable previous UIs
    u1_stock_ui.sh             # Snapmaker U1: give the display back to the stock screen
    kiauh.sh                   # KIAUH extension auto-detection and install
    image.sh                   # Install into a disk image (--target-root) and its --first-boot pass
    plan.sh, logo.sh, helix_print_conf.sh   # the read-only pass's plan, generated banner art, where [helix_print] lives
  kiauh/helixscreen/
    __init__.py                # KIAUH extension constants and install dir detection
    helixscreen_extension.py   # KIAUH BaseExtension implementation
    metadata.json              # KIAUH extension metadata (display name, description)
```

### Module Dependencies

Modules use source guards (`_HELIX_*_SOURCED`) to prevent double-sourcing. The load order in `install-dev.sh` matters -- `uninstall.sh` must be last because it uses functions from other modules.

### Bundled vs Development Installer

| | `install-dev.sh` | `install.sh` |
|---|---|---|
| **Usage** | Development, from repo checkout | End-user, via `curl \| sh` |
| **Modules** | Sources from `lib/installer/` at runtime | All modules inlined by `bundle-installer.sh` |
| **Guard** | Checks `_HELIX_BUNDLED_INSTALLER` is unset | Sets `_HELIX_BUNDLED_INSTALLER=1` |
| **Regeneration** | N/A | `make installer` (writes `build/installer/`) |

The bundles are generated, never committed. `make installer` writes `build/installer/install.sh` and `build/installer/uninstall.sh`, rebuilding only when a module or bundler changed. Every consumer takes them from there: the `release-*` and `deploy-*` targets, `release.yml` (which builds once and publishes that file as both the GitHub release asset and the one-line installer at https://releases.helixscreen.org/install.sh), and `scripts/dev-release.sh`. The bats suite builds its own copies once per run in `tests/shell/setup_suite.bash` (`$INSTALL_BUNDLE`, `$UNINSTALL_BUNDLE`).

The bundler uses `awk` to strip shebangs, SPDX headers, and source guards from each module, then concatenates them with the main orchestration code.

---

## Installation Methods

### 1. One-Line Install (curl)

The primary end-user method. Downloads and runs the bundled `install.sh`:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

**Options:**

| Flag | Description |
|------|-------------|
| `--update` | Update existing installation (preserves config) |
| `--source NAME` | Channel running this install (`helix-installer`, `kiauh`, `helper-script`, `curl`, `other`; anything else maps to `other`). Stored in `config/.install_source` for the opt-in telemetry. A fresh install with no `--source` records `curl`; `--update` keeps an existing marker |
| `--uninstall` | Remove HelixScreen |
| `--clean` | Remove old installation completely, then fresh install |
| `--version VER` | Install specific version (e.g., `--version v1.1.0`) |
| `--local FILE` | Install from a local archive (.zip or .tar.gz, skip download) |
| `--target-root DIR` | Install into a disk image's root filesystem; see [Installing Into a Disk Image](#3a-installing-into-a-disk-image) |
| `--first-boot`, `--first-boot-moonraker` | Finish an image install on the booted printer: the steps before the screen starts, then the ones that need Moonraker (run by `helixscreen-firstboot.service` and `helixscreen-firstboot-moonraker.service`) |
| `FILE` | An existing `.zip`, `.tar.gz` or `.tgz` named on its own is `--local FILE`; any other bare word stays `Unknown option`. Two different archives are refused |

### 2. Local Archive Install

For devices without HTTPS support (e.g., AD5M with BusyBox wget):

```bash
# On your computer: download the release
# On the device:
sh /data/install.sh --local /data/helixscreen-ad5m.zip
```

The installer auto-detects when HTTPS is unavailable and prints manual download instructions.

A handed-over archive is the version installed: `parse_tarball_version` reads it from the
filename for the plan (an unversioned zip shows `local`), and nothing consults the channel or
the network for it. A prerelease archive (or package, below) moves the install to the beta
channel exactly as a prerelease `--version` does, through `match_channel_to_version`, and an
alpha (`-alpha.N`, published only on dev) to the dev channel: the plan reads `(beta)` or `(dev)` and `seed_update_channel` records it for the app (the desktop flavour included,
into its user's `~/.helixscreen` backup as well), unless an existing install's settings.json
names a channel, which wins. A `beta` or `dev` `R2_CHANNEL` from the environment wins over the
version and is recorded the same way. A stable archive and an
unversioned zip move nothing.

### 2a. The Package Beside the Installer

Every release package ships `install.sh` at its root, so `tar -xzf ... && ./helixscreen/install.sh`
is a natural thing for a user to run. With no `--version`, `--local` or `--update`, that
installs the package it sits in (`detect_package_beside_installer` and
`settle_package_beside_installer` in `scripts/lib/installer/release.sh#detect_package_beside_installer`):

- **What counts as a package.** `installer_self_dir` (the directory `$0` lives in; none under
  `curl | sh`) is named `helixscreen`, the tar layout's top directory, and holds `bin/helix-screen`, `ui_xml/`, `assets/` and a release_info.json with a
  `version` and an `asset_name` of the form `helixscreen-<platform>.zip`, which the packaging
  bakes (`write-release-info` in `mk/cross.mk`). The release zip is flat, so unzipped in place
  its payload sits among the directory's other files; that directory never counts, or copying
  it would install everything beside the payload. The plan says `Installing the package next to
  this installer: <version> (<platform>)`.
- **Never an installed tree.** An install ships the same `install.sh` (for offline updates), and
  installing a tree onto itself means nothing, so that copy keeps resolving online. The package
  is dropped when its directory is a known install root (`_HELIX_KNOWN_INSTALL_DIRS`,
  `$KLIPPER_HOME/helixscreen`, the desktop root) or, once `set_install_paths` has run, this
  run's `INSTALL_DIR`. Uninstall runs and the in-app updater (`HELIX_SELF_UPDATE=1`) never look.
- **Platform match.** The package's asset must be the one `helix_self_update_asset` names for
  this host, the same name its self-update would fetch, or the run stops before the pre-flight
  checks with both platforms named (and `--desktop`/`--kiosk` suggested for the two x86
  flavours). The ELF check in `extract_release` still runs after that.
- **Flavour.** On x86 with no flag and no install on disk, an `x86-desktop` package picks the
  desktop flavour and an `x86` package the kiosk (`X86_FLAVOUR_REASON` "the package").
- **Install path.** `use_package_tree` stages the directory as `_ARCHIVE_FORMAT=tree`, and
  `extract_release` copies it (`cp -R`, so the copy belongs to whoever runs the install, as the
  tar path's `-o` gives) where it would unpack an archive; validation, the
  backup/swap and the config restore are the archive's. The user's tree is only read.

### 3. KIAUH Extension

See the [KIAUH Integration](#kiauh-integration) section below.

### 3a. Installing Into a Disk Image

For image builders (a CustomPiOS/MainsailOS module, a board vendor's image script, an OEM factory
image), prestonbrown/helixscreen#1913:

```bash
sh install.sh --target-root /mnt/image --platform pi --local helixscreen-pi.zip \
    [--user pi] [--own-display] [--source NAME] [--skip-kiauh-registration] [--dry-run]
```

`image_install` (`scripts/lib/installer/image.sh#image_install`) is its own mode, like
uninstall: main() branches to it straight after argument parsing and it never reaches the
confirm point. It runs on the builder's machine, so it starts no service, runs no `systemctl`,
`sudo`, `apt` or `udevadm`, asks no Moonraker and reads nothing of the build host's own state.
Every write is the target root plus the path the booted printer sees, and every path written into
a file (unit lines, Moonraker's `path:`) is the printer's path alone. `--target-root /` is the
CustomPiOS case, where the module (`scripts/custompios/helixscreen/`) runs inside the image's
chroot. Any spelling of `/` (`//`, `/.`, a symlink to it) is refused on a booted system
(`_image_host_is_booted`: `/run/systemd/system` exists), so the mode never installs onto the
build host; a missing directory, or one with no `etc/passwd` or `etc/systemd`, is refused too.

- **Inputs.** `--platform pi|pi32` and `--local` are required: an image build installs a pinned
  archive and nothing is downloaded. `--update`, `--uninstall`, `--clean`, `--version`,
  `--standalone`, `--payload-root`, `--desktop`/`--kiosk` are refused with it.
- **User.** `--user`, else `klipper.service`'s `User=` in the image, else the one home holding
  `printer_data`. It must be in the image's `/etc/passwd`, not root, and its home must hold
  `printer_data`, `klipper` or `moonraker`; the install goes in `<home>/helixscreen`, which must
  not exist yet. Ownership is set with the image's numeric ids.
- **Libraries.** `HELIX_PI_RUNTIME_DEPS` is checked against the image's dpkg database
  (`dpkg-query --admindir`); a missing package stops the run with the `apt-get` line to add it.
  An image with no dpkg database is not checked, and the plan says so.
- **Units.** `helixscreen.service` and the update watcher are templated as `install_service_systemd`
  templates them (`_template_service_unit`) and enabled by writing the `.wants` links
  `systemctl enable` would. `helixscreen-firstboot.service` is always enabled.
- **Display.** With no KlipperScreen enabled in the image, HelixScreen starts at boot. With one
  enabled, KlipperScreen keeps the display: HelixScreen and its watcher are installed but not
  enabled, and the summary prints the two commands that switch. `--own-display` removes
  KlipperScreen's `.wants` links instead and records `systemd:KlipperScreen` in
  `.disabled_services`, so an uninstall on the printer enables it again.
- **Moonraker.** `[update_manager helixscreen]` goes into the image's `moonraker.conf` through
  `add_update_manager_section`, and `helixscreen` into `moonraker.asvc`. A Moonraker in the image
  that predates asset_name support (`moonraker_asset_name_support_in`) gets no stanza; an image
  with no `moonraker.conf` yet gets the stanza on first boot.
- **Source.** `.install_source` records `--source` when given, else `other`. A dedicated `image`
  channel needs the app's validator and the telemetry worker's schema to learn it first.
- **First boot.** What needs the printer itself is listed in `config/.first_boot_pending`, one
  step per line with the number of boots it has failed on: `config-links` (the printer_data links,
  whose targets are absolute), `permission-rules`, `alsa`, `remote-screen`, `kiauh` (unless
  `--skip-kiauh-registration`) and `moonraker` when deferred. Two oneshots gated on that file work
  through it. `helixscreen-firstboot.service`, ordered before `helixscreen.service`, runs
  `<install>/install.sh --first-boot`: the local steps only, so the screen never waits on
  Moonraker. `helixscreen-firstboot-moonraker.service`, ordered after it and after
  `moonraker.service` and before nothing, runs `--first-boot-moonraker`: `remote-screen` and
  `moonraker`. Those wait for Moonraker to answer (`HELIX_FIRST_BOOT_MOONRAKER_SECS`, default 120)
  and stay when it never does, since without it the route settles on the LAN; `moonraker` also
  stays unless its restart reported done (`MOONRAKER_RESTART_RC`), and `remote-screen` with no
  nginx finishes at once. `image_first_boot` writes back only the unfinished steps, each with its
  count raised, deleting the file when none is left; a step left over fails that unit, and one
  that has failed on `HELIX_FIRST_BOOT_MAX_TRIES` boots (default 5) is dropped with a warning
  naming it. A release whose bundled `install.sh` predates `--first-boot-moonraker` is refused.
- **Uninstall** on the booted printer is the ordinary `--uninstall`; `remove_first_boot_unit`
  removes both oneshots.

Tests: `tests/shell/test_image_install.bats`, a scratch directory as the image root with every
service, package manager and network path stubbed to record and fail.

### 4. Development Install

From a repo checkout, the modular installer sources modules directly:

```bash
./scripts/install-dev.sh
./scripts/install-dev.sh --update
./scripts/install-dev.sh --uninstall
```

---

## Installation Flow

`main()` (`scripts/lib/installer/main.sh#main`) is split at the confirm point (`scripts/lib/installer/plan.sh#confirm_point`). Everything before it only reads; everything after it, `apply_install()`, changes the machine.

### Before the confirm point (read-only)

1. **Host probe and arguments** -- `host_profile_probe`, `parse_installer_args`, `mod_payload_autodetect`, `detect_package_beside_installer` (before platform detection, since an x86 package's flavour feeds `resolve_x86_flavour`)
2. **Guards** -- refuse an uninstall run from the install dir; refuse to install over a firmware-managed HelixScreen, the Snapmaker U1 case where PAXX's package is what runs (`scripts/lib/installer/main.sh#_refuse_if_firmware_managed`; `HELIX_IGNORE_FIRMWARE_MANAGED=1` overrides it)
3. **Platform detection** -- `detect_platform()` returns one of `cc1`, `k2`, `ad5m`, `ad5x`, `k1`, `snapmaker-u1`, `m1`, `pi`, `pi32`, `x86`, or `unsupported` (plus zmod/guilouz sub-detectors). An in-app update turns `unsupported` into a generic-host build (`platform_hint()`): the running app's key in `HELIX_APP_PLATFORM`, or under `HELIX_SELF_UPDATE=1` alone, the build the `--local` package's `<package>/release_info.json` names when it is `helixscreen-pi.zip` or `helixscreen-pi32.zip` and its binary's ELF header agrees; `unsupported` otherwise exits. On `x86`, `resolve_x86_flavour` then settles desktop vs kiosk, and a desktop install is platform `x86-desktop` from there on (see [x86: Desktop Window or Kiosk](#x86-desktop-window-or-kiosk-x86-x86-desktop))
4. **Firmware detection** -- AD5M/AD5X: `detect_mod_flavor`; K1: `detect_k1_firmware`
5. **Path configuration** -- `set_install_paths()` sets `INSTALL_DIR`, `INIT_SCRIPT_DEST`, `PREVIOUS_UI_SCRIPT`, `TMP_DIR`; `mod_payload_mode_block` settles payload mode; `settle_package_beside_installer` drops a package that is the install itself and refuses one for another platform
6. **Permission check** -- Root required on AD5M/K1; sudo on Pi; refused on `x86-desktop`, which installs as the user and also refuses a directory at its root that is not a desktop install. `--uninstall` branches off here and exits, so it never reaches the confirm point; `parse_installer_args` refuses `--uninstall --dry-run`
7. **Pre-flight checks** -- `detect_missing_unzip`, `check_requirements`, `detect_missing_runtime_deps`, `check_disk_space`, `detect_init_system`, `check_klipper_ecosystem`
8. **Version and release** -- `resolve_update_channel` (update or existing install), then the `--local` filename, the package beside the installer, `--version` or `get_latest_version`, then `match_channel_to_version` on whichever version that settled; `probe_release` HEADs the archive so the plan only offers a release that exists. When every candidate answers 404, `print_release_with_platform_hint` reads the stable, beta and dev manifests in that order and prints the `--version` command for the first release that lists this platform (with `--desktop` for the desktop flavour), or a generic `--version` hint when none can be read. It never installs that release on its own
9. **Detection for the plan** -- `detect_competing_uis` (only stock UIs that are running or would start at boot; one an earlier install already disabled is not listed), `detect_moonraker_integration`, `detect_kiauh` (no Add when the extension is already installed). On a K1 with Creality's services (`stock_klipper`, `guilouz`), `ask_k1_creality_backend` then asks its one question; see "Creality backend choice" below

### The confirm point

`confirm_point` prints the logo banner and the plan screen (Printer, Mode on x86, Found, Install or `Update A -> B`, Remove, Libraries, Disable, Add, Disk, sudo). Then:

- `--dry-run` prints "Dry run, nothing changed." and exits 0. A check that would stop the install has already exited non-zero before this.
- A fresh install with a terminal asks `Continue? [Y/n]`, read from `/dev/tty` (`HELIX_TTY_DEVICE` overrides it). EOF means no. `--yes`, no terminal and `--update` do not ask.
- `--clean` always asks, `Continue? [y/N]`, since that answer is the consent to delete what the Remove line lists. With no terminal it refuses unless `--yes` was given, before anything changes.
- If sudo is needed it asks for the password once, so later steps do not stall on a prompt. The plan's sudo row lists only the reasons that apply, and is left out under NoNewPrivileges, where sudo cannot run.
- It sets `HELIX_CONFIRMED=1`, counts the steps (`plan_count_steps`), closes the "Checking system" step and opens the log.

### After the confirm point (`apply_install`)

One numbered step per phase; a step with nothing to do is skipped under the same conditions that left it out of the count.

1. **Installing libraries** -- apt for unzip and runtime deps (libdrm2/libinput10 on Pi). If apt fails the step reads FAILED and the install continues; `verify_binary_deps` stops it later if a library the binary needs is missing. Under NoNewPrivileges detection plans no libraries and warns which to install by hand
2. **Downloading** (or **Unpacking local archive**) -- R2 CDN primary (`releases.helixscreen.org`), GitHub Releases fallback. This runs before anything touches the running printer, so a failed download leaves it as it was.
3. **Stopping the stock screen** -- `configure_platform` (ForgeX: display mode, screen.sh patching, logged wrapper), then `stop_competing_uis` (GuppyScreen, KlipperScreen, Xorg, stock FlashForge UI)
4. **Installing files** -- `--clean` removal, `stop_service` on update, state migration, then `extract_release`: validates ELF architecture, backs up config, `mv` old to `.old`, re-checks free space when the swap crosses filesystems, rollback on failure
5. **Setting up service** -- systemd unit or SysV init script (templated with `@@HELIX_USER@@`, etc.), `hooks-{platform}.sh` to `$INSTALL_DIR/platform/hooks.sh`, udev/polkit rules, KIAUH extension (`install_kiauh_extension`, honoring `--skip-kiauh-registration`; see "How the Extension Gets Installed"), K1 extras, `verify_binary_deps`
6. **Connecting to Moonraker** -- `printer_data/config/helixscreen` symlink for Mainsail/Fluidd, `[update_manager helixscreen]` section, the release info file
7. **Starting HelixScreen** -- recovery script, install-time printer detection (see [Install-Time Printer Detection](#install-time-printer-detection)), then `start_service`, which waits up to 5 seconds for startup confirmation. On a payload install that replaced a running HelixScreen, `start_service` starts it again inside the mod's chroot (`chroot <chroot> /etc/init.d/S*helixscreen start`, the same script boot runs). A fresh payload install, where the mod starts the UI at the next boot, titles the step **Finishing setup** and ends with "Reboot to start it".

Then `INSTALL_COMPLETE=1`, the old-install cleanups, `finalize_install_log`, `cleanup_on_success` and `print_summary`.

An `x86-desktop` install takes its own short path, `apply_desktop_install` (`scripts/lib/installer/main.sh#apply_desktop_install`), and `plan_count_steps` counts exactly its four steps: Checking system, Downloading (the shared `download_step`), Installing files (`extract_release`, which also refuses a payload that is not the desktop build, then `verify_binary_deps`), and Adding HelixScreen to the app menu. None of the kiosk steps above applies to it.

### Install-Time Printer Detection

After the release is in place but **before** the service starts, the installer tries to
recognize the printer and pre-seed `settings.json` so the first launch lands on (or near)
the right configuration without the user driving the whole wizard. The logic lives in
`scripts/lib/installer/printer_seed.sh`, orchestrated from `main.sh`:

```sh
seed_pid=$(detect_printer_model)          # Tier-1
if [ -n "$seed_pid" ]; then
    seed_settings_for_printer "$seed_pid"          # device-level seed
    install_klipper_include_for_printer "$seed_pid"
else
    seed_from_moonraker_detection || true # Tier-2
fi
```

It runs in two tiers, Tier-1 first and Tier-2 only as a fallback:

**Tier-1 — model fingerprint (`detect_printer_model`).** A filesystem-based binary
fingerprint: it looks for a stock-firmware artifact at a known path that uniquely
identifies a model. Currently the only fingerprint shipped is the Sovol SV06 Ace, keyed on
the presence of the stock `mksclient` binary (e.g. `/home/sovol/printer_data/build/mksclient`).
On a match it seeds the printer's **device-level** blocks (display/input) directly and
installs any Klipper include for that printer. This tier is intentionally narrow — it only
fires for signals strong enough to avoid false positives — so most installs fall through to
Tier-2.

**Tier-2 — Moonraker detection (`seed_from_moonraker_detection`).** When Tier-1 finds
nothing, the installer shells out to the freshly-installed binary:

```sh
helix-screen --detect-printer --host 127.0.0.1 --port 7125
```

That one-shot queries the local Moonraker over REST and prints a JSON verdict (see
[`--detect-printer`](DEVELOPMENT.md#printer-detection---detect-printer) in DEVELOPMENT.md for
the exact shape). Tier-2 parses `preset`, `confidence`, and `runner_up_confidence` from that
verdict. It is a no-op (returns success without seeding) when Moonraker is unreachable, the
verdict carries no `preset`, or the JSON is malformed.

#### The B/C confidence gate

Tier-2 decides what to seed using two numeric thresholds (overridable via environment):

| Variable | Default | Meaning |
|----------|---------|---------|
| `HELIX_DETECT_MIN_CONFIDENCE` | `85` | Minimum top-match confidence to auto-apply a full preset |
| `HELIX_DETECT_MIN_MARGIN` | `10` | Minimum lead over the runner-up (`confidence - runner_up_confidence`) |

```sh
margin=$(( conf - rconf ))
if [ "$conf" -ge "$HELIX_DETECT_MIN_CONFIDENCE" ] && [ "$margin" -ge "$HELIX_DETECT_MIN_MARGIN" ]; then
    # Detection B -> full preset
    seed_full_preset_for_printer "$preset"
else
    # Detection C -> device-level seed + localhost host
    seed_settings_for_printer "$preset"
    _seed_moonraker_host_localhost
fi
```

Note these are **not** lettered confidence levels (there is no A/D). Confidence is a
continuous 0-100 score; "B" and "C" are simply the two seeding *paths* the gate selects:

- **Path B (confident: `confidence >= 85` AND `margin >= 10`).** Auto-apply the full preset
  via `seed_full_preset_for_printer`. This writes the preset's `display` block, merges its
  `printer` block (heaters, fans, LEDs, filament sensors) into `printers["default"]`, sets
  the top-level `"preset"` marker so the app knows a preset is already applied, and sets
  `printers["default"]["wizard_completed"] = false` so the wizard still runs once for the
  user to verify rather than silently trusting the seed.

- **Path C (ambiguous: `confidence < 85` OR `margin < 10`).** Seed only the safe
  **device-level** blocks (`input`, `display`) via `seed_settings_for_printer`, then
  pre-fill `printers["default"]["moonraker_host"] = "127.0.0.1"` so the app can reach
  Moonraker on first launch. Crucially it does **not** write the `"preset"` marker — the app
  re-runs its own detection at startup and asks the user to confirm, rather than committing
  to an uncertain guess.

- **Skip (no-op).** Moonraker unreachable, no `preset` in the verdict, or malformed JSON:
  nothing is seeded and the installer continues.

Seeded printer ids are recorded to `${INSTALL_DIR}/config/.seeded_settings` (idempotently)
so uninstall can be seed-aware.

Because Path B's seed can be wrong on an ambiguous-but-just-over-threshold match, it is
recoverable: re-running the app with `--wizard` (see
[DEVELOPMENT.md](DEVELOPMENT.md#wizard-flags)) clears the `"preset"` marker and host, turning
the next launch back into a full wizard.

### Error Handling

The installer uses `trap 'error_handler $LINENO' ERR` to catch failures. On error:
- Reports the failing line number and exit code
- Cleans up temp files
- Restores backed-up configuration if the install was partially complete
- Prints help resources

### Atomic Extraction with Rollback

The `extract_release()` function in `release.sh` implements a safe upgrade path:

1. Extract archive to a temp directory
2. Validate the `helix-screen` binary exists and has correct ELF architecture
3. Move existing `$INSTALL_DIR` to `$INSTALL_DIR.old`
4. Re-check free space when the staging and install directories sit on different filesystems (`_check_swap_space`)
5. Move extracted content to `$INSTALL_DIR`
6. Restore user config from backup
7. If step 5 fails, automatically roll back from `.old`

**Cross-filesystem free-space re-check.** Step 4 exists because a `mv` within one
filesystem is a rename and needs no space, but across filesystems it is a
copy-then-delete that needs the whole tree's worth — and the staging dir is
routinely on a different partition now (the K2 stages on `/mnt/UDISK` and installs
to `/opt`, a ~240MB overlay). The earlier sizing pass measures *before* the old
install is moved aside, and its tight path then relocates the old install
off-partition assuming the freed space suffices — false whenever the new tree is
materially larger than the old one. `_check_swap_space()` re-measures against
real free space after the move-aside, so an impossible copy fails having written
nothing instead of dying half-way through with ENOSPC. Refusal is not a partial
state: `_restore_install_backup()` puts the previous install back first, then the
installer exits. Pinned by `tests/shell/test_install_swap_space.bats`.

### Archive Ownership

An installed tree must never carry the build machine's uid/gid. Two independent
guarantees, because either one alone leaves a hole:

**Packaging** — releases ship only `.zip` archives, which need nothing: neither `unzip`
(info-zip without `-X`, BusyBox) nor Python's `zipfile` restores ownership from one. A
tarball made with a bare `tar -czvf` would stamp each entry with whatever uid built it
(1001 on the GitHub Actions runner, 1000 on a local build host), so
`tests/shell/test_installer_archive_ownership.bats` fails any release recipe that creates one.

**Extraction** — every `tar` extract passes **`-o`** ("don't restore user:group"). Root
extracts with `--same-owner` by default on both GNU and BusyBox tar, so without this an
install lands owned by a uid with no `/etc/passwd` entry on the printer. This is not
redundant with the packaging fix: archives published before it still carry the old ids.

> `-o` is the **only** portable spelling. BusyBox documents `-o` but has no
> `--no-same-owner` long option, so the long form fails extraction outright on every
> Creality box. GNU tar accepts `-o` as an alias for `--no-same-owner` when extracting.
> Verified on BusyBox 1.29.3 (AD5M), 1.31.1 (K1), 1.33.2 (K2), 1.36.1 (CC1, U1).

**Repair** - `fix_install_ownership()` normalizes the whole tree on every platform, root-run
ones (ad5m/ad5x/k1/k2/cc1/u1) included. Repair is what heals an install whose archive arrived
carrying foreign ids: a measured K2 had 890 of 915 files owned by uid 1001.

The `deploy-*` targets extract with `-o` on the device for the same reason - a dev deploy is
a second way for the build host's uid to reach a printer.

### `NoNewPrivileges` and Self-Update on Pi (systemd)

When helix-screen performs a **self-update** (user presses "Check for Updates", the binary downloads a new archive and spawns `install.sh`), the installer runs as a subprocess of the helix-screen systemd service.

The Pi systemd unit includes:

```ini
[Service]
NoNewPrivileges=true
```

This is a hardening flag that prevents any process in the service's cgroup — including child processes — from gaining new privileges. Concretely: **`sudo` is completely non-functional** inside `install.sh` when spawned by helix-screen.

**Affected operations and how they are handled:**

| Operation | Old behavior | Fixed behavior |
|-----------|-------------|----------------|
| `fix_install_ownership()` — chown files to klipper user | `sudo chown` → fatal exit | Warns and continues; not critical for self-update |
| Remove stale `$INSTALL_DIR.old` | `sudo rm -rf` | Try plain `rm -rf` first; fall back to timestamped name (`*.old.TIMESTAMP`) |
| Cleanup `.old*` dirs post-install | `sudo rm -rf` | Try plain `rm -rf` first; warn and skip if blocked |

**Root-owned `.old` directory** — a common scenario after a manual root-level install leaves behind a root-owned `helixscreen.old/`. The `pi` user cannot remove it even with `sudo` blocked by `NoNewPrivileges`. The installer detects this and creates a timestamped fallback (`helixscreen.old.1234567890`). A one-time manual cleanup is needed on the Pi:

```bash
# Diagnose: find files not owned by the current user
find ~/helixscreen* ! -user "$(id -un)" 2>/dev/null

# Fix: remove root-owned stale backup
sudo rm -rf ~/helixscreen.old
```

**Design principle:** Under `NoNewPrivileges`, the installer must complete the core swap (`mv old → .old`, `mv new → INSTALL_DIR`, restore config) without `sudo`. Anything that requires `sudo` must be either non-fatal or deferred to a manual step.

---

## Output and logging

The output layer is in `scripts/lib/installer/common.sh` (steps, logging), `plan.sh` (plan, summary) and `logo.sh` (banner).

- **Banner and plan.** `print_banner` draws the logo from `scripts/lib/installer/logo.sh`, a generated file (`scripts/render-installer-logo.sh` with `scripts/installer_logo_art.py`, needs Pillow). On a color terminal it first asks the terminal what it can draw (a kitty graphics query, `CSI 16 t` for the cell size, then DA1, which ends the read) and shows a kitty, iTerm2 or sixel image with the logotype beside it; anything else gets half-block (`▀ ▄`) text art, which every terminal font has. `print_plan` (`plan.sh`) lists the rows `confirm_point` set with `plan_set`.
- **Steps.** `step "running title" ["done title"]` opens a step; `step_done [detail]`, `step_fail` and `step_skip` close it. On a terminal the open step is a spinner that becomes a check mark or cross (ASCII marks when the locale is not UTF-8). Without a terminal each step prints one line, `[n/N] <title> ... ok (<detail>)`. A run ends with `print_summary`.
- **Terminal probe.** `ui_detect` looks at stderr, where every log line goes. `HELIX_INSTALL_TTY=0|1` forces no-terminal or terminal.
- **`log_info` vs `log_note`.** `log_info`/`log_success` go to the log file and reach the screen only with `--verbose` or `HELIX_INSTALL_VERBOSE=1`. `log_warn` and `log_error` always show. `log_note` is always shown and always logged; use it for the rare line a regular user must see.
- **`run_logged cmd...`.** Runs a command with its output captured to a temp file and appended to the log. Silent on success; on failure it prints the command, its exit status and the last `RUN_LOGGED_TAIL` (15) lines. With verbose on, the output streams as it arrives. Use it for apt, systemctl and helper scripts instead of letting them write to the terminal.
- **Failure report.** The EXIT trap (`installer_exit_report`) runs only for a run that passed the confirm point. It prints the failed step, a state line from `install_state_line` saying what the run actually changed (nothing, what was stopped, the new install in place but not set up, rolled back), and `Full log: <path>`.
- **Log location.** The log is written to the scratch dir while the run is going, then `finalize_install_log` moves it to `install_log_dest`: `$KLIPPER_HOME/printer_data/logs/helixscreen-install.log` when `printer_data` exists (Mainsail and Fluidd list it), otherwise `logs/helixscreen-install.log` under `install_state_root` (outside the install dir, which an update replaces whole). The previous run's log is kept as `.1`.
- **Environment.** `HELIX_INSTALL_VERBOSE`, `HELIX_INSTALL_TTY`, `HELIX_INSTALL_LOGO=kitty|iterm|sixel|text` (skips the terminal query and forces that logo), and `HELIX_TTY_DEVICE` (the file the `Continue?` prompt and the logo query use; tests point it at a nonexistent path so no prompt can block).

### Machine-readable progress

`--progress` makes a driving program (the desktop installer over SSH) able to follow a run. The human output stays on stderr, unchanged; stdout carries one line per event, tab-separated, every line starting `HELIX-PROGRESS`:

| Line | Meaning |
|------|---------|
| `platform<TAB><platform>` | Once, after platform detection. |
| `step<TAB><n><TAB><total><TAB><status><TAB><title><TAB><detail>` | `status` is `start`, then exactly one of `ok`, `fail`, `skip` for the same `n`. `detail` is empty on `start` and `skip`. A skipped step's number is reused by the next step, matching the `[n/N]` the human output shows. |
| `result<TAB>ok` / `result<TAB>fail<TAB><reason>` | Last line of every run, sent from the exit handler. `reason` is the failing step's reason, else `exit <status>`. |

A run that fails before platform detection (a bad argument, for one) sends `result` with no `platform` line. When no step named a reason, the `fail` reason is `exit <status>`. The `platform` value is the final one the install uses, so a desktop x86 run reports `x86-desktop`.

Tabs, newlines and carriage returns inside a title or detail become single spaces, so a record never splits. All emission goes through `_progress_emit` in `scripts/lib/installer/common.sh`; without `--progress` it prints nothing.

## The Desktop Installer as a Consumer

The desktop easy installer ([`prestonbrown/helix-installer`](https://github.com/prestonbrown/helix-installer), a Tauri app) installs HelixScreen by driving this installer over SSH. It never reimplements an install: it fetches a release and `install.sh` on the user's computer, uploads both to the printer, and runs `install.sh` there. The contract it relies on is in this repository, so a change to any of the following needs the app's maintainers told and its `helix_install` step (`crates/core/src/steps/helix_install.rs` in that repo) re-checked.

### What it runs

For an install or update it uploads `install.sh` and the platform's release zip to a recipe-chosen directory on the printer (`/tmp` by default, `/usr/data` on a K1, `/mnt/UDISK` on a K2, `/data` on an AD5M) and starts, detached:

```
sh <dir>/install.sh --local <dir>/<zip> --progress [--update] [--dry-run]
```

An uninstall uploads only the script and runs `sh <dir>/install.sh --uninstall --progress`. A non-root login runs the whole command through `sudo -S`, since a detached job can't answer a sudo prompt; `install.sh` then finds the Klipper service user itself, never from who started it.

- **`--dry-run`** is how the app proves the printer will take the install before it commits. It runs first, with the same arguments, and must exit at the confirm point having changed nothing. A check that would stop the real install must therefore fail the dry run too, which is already true because every such check runs before `confirm_point`. The app then runs the real install without `--dry-run`.
- **`--progress`** is how it follows the run. It parses the tab-separated `HELIX-PROGRESS` lines described under [Machine-readable progress](#machine-readable-progress) from the job's output and ignores every other line. A run is a success only when the app sees `result<TAB>ok`. The `platform` line is checked as soon as it appears: if it names a platform other than the one the printer's recipe chose, the app kills the run before the first change. Keep `platform` as the first event, before anything that changes the machine.
- **Version gate.** Before uploading, the app reads the fetched `install.sh` and refuses one with no `--progress)` case arm, so an older script that would only print its usage is never sent.
- **Silence.** If `install.sh` prints nothing for 15 minutes the app treats it as hung. Extracting on a MIPS printer's flash can take minutes without a line, so a step that waits on slow hardware should keep emitting.

### What it reads from a release

| Input | Where | Used for |
|-------|-------|----------|
| Release list | `https://releases.helixscreen.org/<channel>/manifest.json` for `stable` and `beta` | `tag`, an optional `version`, and `assets.<platform>` = `{url, sha256}`. The app picks the newest of the channels it is allowed to read and downloads the platform's `url`, checking its `sha256` |
| `install.sh` | The GitHub release `tag`'s asset named `install.sh` | Uploaded to the printer. The app checks it against the asset's `digest` |
| Platform keys | `assets.<platform>` | The keys the app asks for today: `pi` and `pi32` (generic Klipper hosts, picked from the host's CPU, and QIDI printers, which use `pi`), `k1`, `k2`, `ad5m`. A key the release list lacks makes the install fail with "has no build for platform" |

The zip's file name is taken from the last segment of its `url` and has to be a plain name (letters, digits, `.`, `-`, `_`, `+`).

An update never installs an older version over a newer one: the app reads the running `helix-screen` (its release info file or its `--version` line), and with nothing running, the highest version found in any install location and Moonraker. If it can't tell, it refuses.

### Release assets that must keep their names

The unversioned `helixscreen-ad5m.zip` and `helixscreen-ad5x.zip` release assets **must stay**. ZMOD seeds a release info file on the printer whose `asset_name` is `helixscreen-ad5m.zip` or `helixscreen-ad5x.zip`, and the Moonraker `type: web` update manager then downloads the asset of that name from the latest release. Renaming or dropping either leaves ZMOD printers unable to update HelixScreen, with no error on our side, so the release check in [Distribution Partners](#distribution-partners) fails a release that lacks them. `release.yml` likewise keeps publishing the `k1` and `ad5x` archives under their retired board keys for the same reason: deployed binaries still ask for them.

## Distribution Partners

Several firmware mods and tools install or update HelixScreen with their own code (#1911). The table below is one row per partner the code and the partners' public sources show; it is rendered from `scripts/distribution_partners.json`, which also drives the release check, so edit the JSON and run `scripts/distribution_partners.py doc docs/devel/INSTALLER.md --write`, never the table by hand. `tests/shell/test_distribution_partners.bats` fails when the two disagree.

- **Fetches** is the exact release asset name, `{tag}` being the release tag (`v1.2.3`). "via install.sh" marks a name the partner never writes itself: it runs our installer, and that is the name `_release_candidates` in `scripts/lib/installer/release.sh` asks for on the partner's hardware.
- **The release check.** `release.yml`'s `release` job runs `scripts/distribution_partners.py check release-files --tag <tag> --platforms "<the matrix it built>"` after the Android asset check and before anything is published. A missing name fails the release and names the partner that fetches it. A tag push checks under the pushed tag; a dry run, whose tag is synthetic, checks under `v` plus `VERSION.txt`, the version the archives are named from. A dry run that builds a platform subset requires only the assets that subset produces, plus `install.sh`.
- **Owner and contact.** The owner is who on our side holds the partner relationship: the maintainer, `prestonbrown`, for every partner. The contact is the person on the mod's side and reads "TBD" until the owner reaches that mod. Asking each partner that runs `install.sh` to pass an `--source` tag (#1912) belongs with that outreach; today only our KIAUH extension passes one.

<!-- distribution-partners:begin (scripts/distribution_partners.py doc --write) -->
| Partner | Hardware | Fetches (exact asset name) | How it finds the release | Install source flag | How it starts us | Incumbent screen | Owner | Contact | Sources |
|---|---|---|---|---|---|---|---|---|---|
| **Z-Mod** (ghzserg/z_ff5m, ghzserg/z_ad5x, ghzserg/z_c5pro) | AD5M / AD5M Pro, AD5X, Creator 5 Pro | `helixscreen-ad5m.zip`<br>`helixscreen-ad5x.zip` | Moonraker `type: web` update manager on repo `prestonbrown/helixscreen` (GitHub latest release), downloading the asset named by the `asset_name` that Z-Mod seeds in /srv/helixscreen/release_info.json | none: Z-Mod extracts the zip itself and never runs install.sh | Z-Mod's own `S80helixscreen` from `/srv/helixscreen`, selected with `DISPLAY_OFF HELIX=1` | Stock screen; GuppyScreen and HelixScreen are both offered | prestonbrown | TBD | https://github.com/ghzserg/z_ad5x/blob/b3931ad80ec42496f948c9b780bb5216ec68ca1c/.shell/root/start.sh (release_info.json seeding; same lines in z_ff5m 5634a8b8f9 and z_c5pro 6d5a8709c1)<br>https://github.com/ghzserg/z_ad5x/blob/b3931ad80ec42496f948c9b780bb5216ec68ca1c/.shell/plugman/plugins.json (`helixscreen`: type web, repo, path)<br>https://github.com/ghzserg/z_ad5x/blob/b3931ad80ec42496f948c9b780bb5216ec68ca1c/.shell/root/S80helixscreen<br>https://github.com/ghzserg/zmod/blob/main/docs/en/System.md (`DISPLAY_OFF GUPPY=0 HELIX=1`) |
| **Forge-X** (DrA1ex/ff5m) | AD5M (armv7l), AD5X (mips) | `install.sh`<br>`helixscreen-ad5m.zip` (via install.sh)<br>`helixscreen-ad5x.zip` (via install.sh) | Forge-X has no HelixScreen code. The user runs our install.sh, which reads the R2 channel manifest and falls back to the GitHub release; on a Forge-X host it installs the payload contract | none (records `curl`) | The service lands in the mod chroot's `/etc/init.d`, started by Forge-X's own bootstrap (INSTALLER.md § Mod-Managed Hosts) | GuppyScreen | prestonbrown | TBD | https://github.com/DrA1ex/ff5m/tree/d14d214956ac1674708392592d833ebc67aca225 (no HelixScreen reference in the tree)<br>scripts/lib/installer/release.sh#_release_candidates (zip by fixed name; the tar by tag only for releases that shipped one)<br>scripts/lib/installer/platform.sh#get_download_platform<br>docs/user/guide/install-ad5m.md (Forge-X ships GuppyScreen) |
| **PAXX (Snapmaker U1 Extended Firmware)** (paxx12/SnapmakerU1-Extended-Firmware) | Snapmaker U1 | `helixscreen-snapmaker-u1-{tag}.tar.gz` (**known break**: Releases ship no tarballs since v1.1.0; PAXX's extended-pkg must fetch helixscreen-snapmaker-u1.zip instead) | `extended-pkg helixscreen download` fetches `https://github.com/prestonbrown/helixscreen/releases/download/v${PKG_VERSION}/<asset>` at the version pinned in the firmware, checked against a pinned sha256 | none: extended-pkg unpacks the archive and never runs install.sh | The lmd.d/30-helixscreen.sh hook bind-mounts `helix-screen` over `/usr/bin/gui` when `[components] gui` is `helixscreen`; in-app self-update is off | Stock Snapmaker GUI; HelixScreen is an opt-in setting (Touchscreen GUI, Experimental) | prestonbrown | TBD | https://github.com/paxx12/SnapmakerU1-Extended-Firmware/blob/7f435c38e011c8f5e24512f617d3bdfacb65b881/overlays/firmware-extended/69-app-helixscreen/root/usr/local/share/extended-pkg/helixscreen (PKG_URL, PKG_VERSION=1.0.8)<br>https://github.com/paxx12/SnapmakerU1-Extended-Firmware/blob/7f435c38e011c8f5e24512f617d3bdfacb65b881/overlays/firmware-extended/69-app-helixscreen/root/etc/hooks/lmd.d/30-helixscreen.sh<br>https://github.com/paxx12/SnapmakerU1-Extended-Firmware/blob/7f435c38e011c8f5e24512f617d3bdfacb65b881/overlays/firmware-extended/69-app-helixscreen/root/usr/local/share/firmware-config/functions/26_settings_snapmaker_components_gui.yaml |
| **KIAUH** (dw-0/kiauh (the extension is ours: scripts/kiauh/helixscreen/)) | Any Klipper host KIAUH manages (Pi, x86) | `install.sh` | Our KIAUH extension pipes `https://releases.helixscreen.org/install.sh` into `sh`; install.sh then resolves the host's platform archive. Upstream KIAUH has no HelixScreen code; our installer copies the extension in | `--source kiauh` | install.sh's systemd unit | None (a host tool; it also offers KlipperScreen) | prestonbrown | TBD | scripts/kiauh/helixscreen/__init__.py (HELIXSCREEN_INSTALLER_URL)<br>scripts/kiauh/helixscreen/helixscreen_extension.py (`--source kiauh`)<br>scripts/lib/installer/kiauh.sh#install_kiauh_extension |
| **OpenCentauri COSmos** (OpenCentauri/cosmos) | Elegoo Centauri Carbon 1 | `install.sh`<br>`helixscreen-cc1.zip` (via install.sh) | The firmware's Yocto recipe builds HelixScreen from source (`gitsm://` on `main` at a pinned SRCREV), so it fetches no release asset. Our install guide has users run install.sh, which fetches the cc1 archive | none (records `curl`) | install.sh registers HelixScreen with COSmos's `gui-switcher` through an allowlist wrapper | grumpyscreen, atomscreen or guppyscreen, chosen with `config-manager ui screen_ui` | prestonbrown | TBD | https://github.com/OpenCentauri/cosmos/blob/main/meta-opencentauri/recipes-apps/helixscreen/helixscreen_0.1.bb (SRC_URI, SRCREV)<br>docs/user/guide/install-cc1.md |
| **Creality Helper Script** (Guilouz/Creality-Helper-Script) | Creality K1 series | Nothing | Nothing: the script has no HelixScreen code. install.sh reserves `--source helper-script`, but nothing passes it yet | none yet (`helper-script` is reserved) | Not applicable | GuppyScreen (the script's own installer) | prestonbrown | TBD | https://github.com/Guilouz/Creality-Helper-Script/tree/b46787a61b3ce2f04ec04d115a73a46c26814057 (no HelixScreen reference; scripts/guppy_screen.sh)<br>scripts/lib/installer/printer_seed.sh (the accepted --source names) |
| **Simple AF** (pellcorp/creality) | Creality K1 series | Nothing | Nothing: its installer only skips installing GrumpyScreen when `/etc/init.d/S99helixscreen` exists | none | Not applicable | GrumpyScreen | prestonbrown | TBD | https://github.com/pellcorp/creality/blob/main/k1/installer.sh (`HelixScreen detected skipping GrumpyScreen`) |
<!-- distribution-partners:end -->

## Mod-Managed Hosts: the Payload Contract (Forge-X)

Some Adventurer hosts run a firmware **mod** - a git-managed tree that owns the machine's
userland, its own service mechanism, and its own OTA. Forge-X (`DrA1ex/ff5m`) is the mod this
contract supports, on both boards it selects between (`armv7l` AD5M, `mips` AD5X); Z-Mod hosts
keep the standalone flow. On a mod host the roles invert: **the mod owns the UI service, the
boot path, and the update cadence** - the installer's job is to place and refresh a payload,
not to run a machine.

### The probe and the guard

`scripts/lib/installer/host_profile.sh` probes once, before any path is chosen, and answers
capability questions (`HOST_MOD_ROOT`, `HOST_MOD_CHROOT`, `HOST_CHROOT_STATE`,
`HOST_SERVICE_MECHANISM`, `HOST_PLATFORM_HOOK_KEY`, ...). The mod's own
.shell/platform.sh presence is the marker - their source of truth, robust to their
refactors - and the chroot each board carries (one derivation off its `DATA_MNT`: 
`/usr/data/.mod/.forge-x` on AD5X, `/data/.mod/.forge-x` on AD5M) is what qualifies a host
for the payload contract. A tree without a chroot is a half-installed mod: recognized,
guarded, never auto-armed.

No other module tests vendor markers. `host_path_is_mod_owned` recognizes the mod namespaces
**canonically** - marker-independent - so a half-uninstalled mod is still protected, and the
fatal guard (`host_refuse_mod_owned`) sits in front of every destructive step: update
backups, `rm` loops, Moonraker NetDeploy arming, uninstall sweeps, scratch-dir selection.
One exemption exists (`HELIX_MOD_PAYLOAD`, set only by the payload contract itself) and its
blast radius is the payload root's contents - never a `mv` or wholesale `rm` of the root,
never anything else under the mod's tree.

### What a payload install is

On a verified mod host a bare install is the payload contract, no flags:

- The payload root is `<mod-tree-parent>/mod_data/helixscreen` - a **sibling of the mod's
  git tree** (`/opt/config/mod_data/helixscreen` on AD5M, `/usr/data/config/mod_data/`
  `helixscreen` on AD5X), never inside it: Forge-X's OTA is a `git_repo` update_manager and
  a Feather "reset" runs `git reset --hard` + `git clean -fd`, which deletes every untracked
  path in the tree. `mod_data` is the one directory per layout that exists on the host and
  is chroot-visible on both boards (the `/opt/config` bind) yet outside that reach. Because
  the root is outside the mod namespaces, `host_path_is_mod_owned` does not match it - the
  guard protects the *mod's* files, and this root is ours.
- Contents are replaced **in place** - the root's inode never changes; `config/` and
  `platform/` survive every update; an existing `helixscreen.env` is preserved byte-identical
  (the incoming one lands beside it as `.env.new`). Inside `config/` the incoming release
  merges at file level: a name the payload lacks lands, and a file the release ships and owns
  (the init script the chroot service is installed from, the helper scripts) replaces the old
  copy, while a user config name (`HELIX_USER_CONFIG_FILES`, `HELIX_USER_CONFIG_DIRS`, tested by
  `scripts/lib/installer/platform.sh#helix_is_user_config_name`) is never overwritten.
- **No service is installed on the host.** The service lands inside the mod chroot's
  `/etc/init.d`, which the mod's own bootstrap (`<chroot>/.root/start.sh`) starts at boot; nothing
  host-side iterates an `/etc/init.d`. An update that replaced a running UI (`mod_payload_restarts_ui`)
  restarts it through that same script, run with `chroot`, since the display is already ours. A fresh
  install leaves the first start to the reboot: the display mode and the disabled stock UI only settle
  at boot. So does an adopted legacy root, which boots from the host's S90, and a root whose binary the
  chroot cannot reach. Only a `helix-screen` process confirms the start, polled with `pidof` from
  the host whatever the init script's exit status (it exits 0 with nothing running when its
  `DAEMON_DIR` does not resolve, and non-zero over a running UI when it cannot write its pid
  file); an unconfirmed start is a warning, and the summary asks for a reboot. A confirmed start
  sets `HELIX_UI_CONFIRMED`, which also suppresses the "You may need to reboot" hedge (`scripts/lib/installer/plan.sh#print_reboot_note`).
- **Nothing is written to any mod-owned Moonraker conf.** The mod's `moonraker.conf` is
  git-tracked - dirtying it breaks their OTA. The sanctioned include point is
  `mod_data/user.moonraker.conf`, which gains an `[update_manager helixscreen]` stanza (`type:
  web`) whenever a Moonraker update can replace the payload safely; see
  [Moonraker updates of a payload](#moonraker-updates-of-a-payload).
- The binary is **linked against the mod chroot's glibc** and runs inside it; host-side
  execution failing is the expected state, warned not errored.

Flags are overrides, named for what they do: `--standalone` (self-managed install beside the
mod, with a warning that the mod will not start it) and `--payload-root PATH` (where).
`--auto-update` is accepted and ignored. The uninstall direction mirrors this: `install.sh
--uninstall` auto-arms; the standalone `uninstall.sh` run bare refuses removal and requires
its explicit `--mod-payload` - removal must never be the destructive default of a bare
uninstaller.

Two lifecycle invariants hold across every entry point (one shared resolver,
`flag > recorded root > probed default`, every tier passing the same
last-component-`helixscreen` name gate that refuses `--payload-root /usr/data` outright):
after any successful install that leaves a payload in place, the record in `mod_data` names
that payload's root; and only terminating removals consume the record - `--clean` continues
into a fresh install and must not orphan the record the fresh install relies on.

### Moonraker updates of a payload

Moonraker's `type: web` updater removes `path:` and extracts the release zip in its place
(Config Survival on Updates below), so `scripts/lib/installer/moonraker.sh#payload_updater_blocker`
arms it for a payload only when all of these hold, and otherwise logs which one failed and
removes a stanza an earlier install left in the user conf:

- The root is outside the mod's tree. `host_refuse_mod_owned` exempts payload runs, so an
  operator's in-tree `--payload-root` is refused here.
- The user config lives outside the root: `config/settings.json` is a link into
  `printer_data/config/helixscreen` (`setup_config_symlink`). On Forge-X that is
  `/root/printer_data/config/helixscreen`, the same directory as `/opt/config/helixscreen`.
- The mod's chroot reaches the root. Moonraker runs in it, so `path:` is the spelling
  `resolve_chroot_daemon_dir` found (`update_manager_path`), and an adopted legacy root
  outside the chroot's binds gets no stanza.
- Moonraker downloads this platform's zip. Forge-X ships a Moonraker with zip_deploy.py,
  which downloads a release's `assets[0]` whatever release_info.json names (#993).
  GitHub lists assets sorted by name and releases carry no `.tar.gz` assets, so
  `helixscreen-ad5m.zip` is `assets[0]`. Only one asset can be first, so a Moonraker without
  `asset_name` support gets a stanza only on that platform
  (`scripts/lib/installer/moonraker.sh#old_moonraker_may_arm`); the Forge-X AD5X needs a
  Moonraker that reads `asset_name`. The stanza is listed only on the stable channel
  ([Listed on Stable only](#listed-on-stable-only)), where Moonraker reads `releases/latest`.

No `managed_services` is written: Forge-X's `[machine]` provider is `simple`, which restarts
a service by running `<script_path>/<name> restart` from the mod's tree, and its
`moonraker.asvc` is in that tree too, so Moonraker cannot be given a HelixScreen service
without editing the mod. HelixScreen restarts itself instead: on Moonraker's
`notify_update_response` for `helixscreen` with `complete: true`,
`src/update/update_checker_moonraker.cpp#handle_external_update_complete` exits, `helix-watchdog`
starts the extracted binary, and that binary runs the extracted `restore-user-config.sh`
before it reads its config (no service manager restarts it on Forge-X; Config Survival
below). A Moonraker update leaves the chroot's `/etc/init.d/S90helixscreen` as the
installer wrote it; the next installer run refreshes it.

What the update loses: files kept only inside the root, which are all regenerated
(`logs/`, and in `config/` the telemetry queue and snapshot, event_journal.json,
`.crash_restart_count`, `settings.json.pre-migration`, `helixscreen.env.new`).
`restore-user-config.sh` relinks the user files and restores the platform hooks file from the
`.platform_hook` record in printer_data.

Uninstall removes the stanza from the user conf (`remove_update_manager_section`, through
`find_moonraker_conf`'s mod-host answer), leaving the rest of the file as it was.

### The scope boundary - and why it is safe everywhere else

Every behavior above keys on probe answers that are only set when a mod tree or mod chroot
exists. On any other host - Pi, CC1, Snapmaker U1, K1/K2, plain Linux - the probe answers
"no mod": guards are inert (nothing mod-owned exists), the contract cannot arm, services and
paths resolve exactly as before. The **architecture** layers are vendor-neutral on purpose -
one flavor detector (`forge_x | zmod | stock`), one C++ platform predicate
(`platform_info.h`'s `flashforge_mod_tree`, which also fixes Forge-X rigs'
self-update classification), zero vendor literals in generic code - so the next mod flavor
is one module touch, not a sweep. The **feature** activates only on the verified shape:
both Forge-X boards today; Z-Mod and everything else keep their existing flows.

### Legacy AD5M installs

AD5M Forge-X hosts that installed HelixScreen before this contract run a standalone root
(`/opt/helixscreen`) with an `S90helixscreen` service. The payload install detects that root
and offers **adopt-or-warn**: adopting makes the legacy root the payload root (outside the
mod's tree - also the OTA-durable answer - recorded like any payload root), and **keeps the
S90 service, which is then the payload's only boot path** (the mod's bootstrap only starts
its own tree; the payload contract installs no HOST service, and the adopted root keeps
its S90 as the only boot path; the S90 bakes `DAEMON_DIR` at
install time so it boots the adopted root's refreshed `bin/`). Declining proceeds at the
mod's default with the exact manual migration commands printed. Neither branch deletes or
de-execs anything; the operator executes those steps.

### Vendored-script edits are contained

The display takeover edits the mod's screen.sh (backlight and drawing guards). Every
rewrite is validated (`bash -n`) against a candidate before replacing the original, with
restore-on-failure, and the uninstall restore runs exactly once per process - a consumed
record never falls back to rewriting a display mode the rig did not have.

## Platform-Specific Installation

### Raspberry Pi (`pi`, `pi32`)

| Setting | Value |
|---------|-------|
| **Detection** | `/etc/os-release` contains Debian/Raspbian, or `/home/pi`, `/home/biqu`, `/home/mks` exists |
| **32/64-bit** | `getconf LONG_BIT` determines userspace bitness (64-bit kernel with 32-bit userspace is common) |
| **Install dir** | Auto-detected — see the cascade below. `~/helixscreen` in every case with a non-root service user; `/opt/helixscreen` only for root installs |
| **Klipper user** | Detected via systemd service owner, process table, printer_data scan, or well-known users (biqu, pi, mks) |
| **Init system** | systemd (service template with `@@HELIX_USER@@` substitution) |
| **Runtime deps** | `libdrm2`, `libinput10` installed via apt |
| **Config symlink** | Per-file: user-owned config lives in `~/printer_data/config/helixscreen/` and each `$INSTALL_DIR/config/<file>` is a symlink into it (`setup_config_symlink`). Per-file, not a directory symlink, because the install's `config/` also holds packaged files an update replaces - only `HELIX_USER_CONFIG_FILES` (settings.json, helixscreen.env, .disabled_services, tool_spools.json, pending_remap.json, crash_history.json) and `HELIX_USER_CONFIG_DIRS` (custom_images, themes, printer_database.d) outlive an update |

#### Pi install-directory cascade

`detect_pi_install_dir()` in `scripts/lib/installer/platform.sh`, first match wins:

| # | Condition | Result |
|---|-----------|--------|
| 1 | `INSTALL_DIR` set by the user | that path, after `validate_install_dir` |
| 2 | An install already on disk (`<dir>/bin/helix-screen` exists) | that path |
| 3 | `~/klipper` or `~/moonraker` exists | `$KLIPPER_HOME/helixscreen` |
| 4 | `~/printer_data` exists | `$KLIPPER_HOME/helixscreen` |
| 5 | `moonraker.service` is active | `$KLIPPER_HOME/helixscreen` |
| 6 | Non-root service user whose home they own | `$KLIPPER_HOME/helixscreen` |
| 7 | Otherwise (root installs) | `/opt/helixscreen` |

Rule 2 exists because the cascade's answer is not stable across releases: a box that
matched one branch on first install can match a different one later, and moving the
install would orphan the old tree and the config inside it. An install on disk always
wins over a fresh decision.

Rule 6 exists because of how an update applies. `install.sh` prefers renaming the
install root (`mv <root> <root>.old; mv <new> <root>`), and rename mutates the
**parent's** directory entries — so it is the parent that has to be writable by the
service user. `/opt` is root-owned and the service runs unprivileged, which leaves only
the in-place fallback: delete the root's contents, then move the new ones in. That path
works and is kept, but it deletes before it moves, so an interruption leaves a partial
tree (#970). Escalation does not rescue it either: `helixscreen.service` sets
`NoNewPrivileges=true`, so `sudo` fails from the app and from the `install.sh` it forks.

Rule 6's shape is the standalone display: a Pi driving a panel with Klipper and
Moonraker on another host, so rules 3-5 all miss. Before rule 6 existed those boxes
landed on `/opt/helixscreen` and were the only layout depending on the in-place path.
See `UPDATE_SYSTEM.md` for how `self_update_supported()` reads the resulting tree.

### FlashForge Adventurer 5M -- Forge-X Firmware (`ad5m`, `forge_x`)

The `--standalone` layout on this firmware (the payload contract above is what a bare
install uses):

| Setting | Value |
|---------|-------|
| **Detection** | `armv7l` + kernel contains `ad5m` or `5.4.61` |
| **Firmware** | Forge-X detected by `/opt/config/mod/.root` directory |
| **Install dir** | `/opt/helixscreen` (`--standalone` only) |
| **Init script** | `/etc/init.d/S90helixscreen` (host-side, `--standalone` only) |
| **Previous UI** | `/opt/config/mod/.root/S80guppyscreen` |

**ForgeX-specific patches (all reversible on uninstall):**

- **Display mode**: switches `variables.cfg` display to `HEADLESS` -- the slot Forge-X asks custom screens to occupy, because any other slot risks failed OTA updates and repeated Moonraker recovery prompts. The takeover probes `STOCK`/`FEATHER`/`GUPPY` (and `HEADLESS` as an arrival state for upgrades) and records the pre-install mode to `mod_data/helixscreen_prev_display`. Under `HEADLESS` the mod's start.sh starts neither tslib nor GuppyScreen; the installer still de-execs `S80guppyscreen`, the `guppyscreen` launcher (reachable via zdisplay.sh in any mode) and `S35tslib` as belt-and-braces. Backlight is not a reason to pick a mode: the mod's screen.sh path is mode-independent.
- **Stock UI disable**: Comments out `ffstartup-arm` in /opt/auto_run.sh
- **screen.sh backlight patch**: Blocks non-100 backlight changes when HelixScreen active (allows S99root init cycle)
- **screen.sh drawing patch**: Guards whichever of `draw_splash`, `draw_loading`, `boot_message`, `splash_start` the installed Forge-X version actually has, each label verified individually, so the mod's splash cannot draw over us
- **logged wrapper**: Wraps `/opt/config/mod/.bin/exec/logged` to strip `--send-to-screen` flag (prevents direct framebuffer writes)

### FlashForge Adventurer -- Forge-X Payload Mode (`ad5m`/`ad5x`, `forge_x`)

What a bare install actually does on a verified Forge-X host (either board - the probe keys
on the mod's shape, `mips` selects the AD5X hook, everything else the AD5M's):

| Setting | Value |
|---------|-------|
| **Detection** | mod tree + Buildroot chroot probed by `host_profile.sh` (.shell/platform.sh marker) |
| **Install dir** | `<mod-tree-parent>/mod_data/helixscreen` - `/opt/config/mod_data/helixscreen` (AD5M), `/usr/data/config/mod_data/helixscreen` (AD5X). A **sibling** of the mod's git tree: the OTA's `git clean -fd` and a Feather reset cannot reach it, and the `/opt/config` bind makes it chroot-visible on both boards |
| **Config** | `mod_data/helixscreen/config` - interior to the payload root, preserved by every in-place update |
| **Init script** | inside the mod chroot: `<chroot>/etc/init.d/S90helixscreen` (AD5M) / `S80helixscreen` (AD5X), started by the mod's `<chroot>/.root/start.sh` |
| **Cache / logs** | AD5M: `/data/.helixscreen/{cache,logs}`. AD5X: `/opt/config/mod_data/helixscreen-state/cache` and `/opt/config/mod_data/log/helix.log` - never inside the payload root, which every update replaces |
| **Payload root record** | `mod_data/helixscreen_payload_root` (the uninstaller's `flag > record > default` resolver) |
| **Uninstall** | `install.sh --uninstall` auto-arms; the standalone `uninstall.sh` needs `--mod-payload` (optionally `--payload-root`) |

Runtime caches never live inside the payload root: an update replaces everything in it
except `config/` and `platform/`, so a cache there would be wiped on every refresh.

### FlashForge Adventurer 5M -- Klipper Mod (`ad5m`, `klipper_mod`)

| Setting | Value |
|---------|-------|
| **Firmware** | Detected by `/root/printer_software` or `/mnt/data/.klipper_mod` |
| **Install dir** | `/root/printer_software/helixscreen` |
| **Init script** | `/etc/init.d/S80helixscreen` |
| **Previous UI** | `/etc/init.d/S80klipperscreen` |
| **Xorg** | Stopped and disabled (`S40xorg`) since HelixScreen uses fbdev directly |

### Creality K1 Series -- Simple AF (`k1`, `simple_af`)

| Setting | Value |
|---------|-------|
| **Detection** | Buildroot OS + `/usr/data` + 2+ K1 indicators (pellcorp, printer_data, get_sn_mac.sh, etc.) |
| **Firmware** | `detect_k1_firmware`: `/usr/data/pellcorp` is `simple_af`, else `/usr/data/helper-script` is `guilouz`, else `stock_klipper`. GuppyScreen is not a marker. Only `simple_af` skips stopping the stock stack (`S99start_app`) and installing `S99creality-backend` |
| **Creality backend choice** | `scripts/lib/installer/competing_uis.sh#resolve_k1_creality_backend` decides, in order: `K1_CREALITY_BACKEND_ENABLED` in the installer's environment, the same key in `config/helixscreen.env`, then an init script we recorded in `.disabled_services` that is now missing or not executable (the user turned it off; read as a choice only while the HelixScreen init script exists, since an uninstall or a firmware restore removes it and can leave the ledger behind). The launcher accepts the key but never exports it, so the in-app updater's environment cannot outrank the file; the first resolve of a run decides. A resolved 0 is saved to `helixscreen.env`, so updates, config migration, a kept-config reinstall and `config/creality-backend.init` at boot all honor it; an off backend is never started by an update. `apply_k1_creality_backend <1|0> save|resolved` is the one step that applies a choice on a running printer (1: install and start the script; 0: stop the three servers and de-execute it); `save` also writes the choice and is what a person's answer needs, `resolved` is for a choice `resolve_k1_creality_backend` settled; it refuses (non-zero, nothing changed) any other or missing argument and any printer but a stock or Helper Script K1 (the caller sets `K1_FIRMWARE`), and returns non-zero when a step fails; an absent key means not chosen yet. **The question:** a new install with nothing chosen and a terminal asks "Keep Creality Print and Creality Cloud working?" once (`#ask_k1_creality_backend`), before the confirm point; the default is how the services were found (running, or started at boot by our script or `S99start_app`), and an answer is saved either way. With no terminal, `--yes`, `--dry-run` or end of input they stay as found, and only a found-off 0 is saved. `--update` and in-app updates never ask, and with no choice made they resolve to on. **From the app:** Settings > System runs `scripts/k1-creality-services.sh on\|off` from the install tree (shipped in the `mips` package beside `common.sh`, `competing_uis.sh` and `platform.sh`), which sets `K1_FIRMWARE` only where `detect_platform` says `k1`, calls `apply_k1_creality_backend` with `save`, and exits 3 when the servers followed but the choice could not be saved, otherwise non-zero when they did not follow. Uninstall drops the script's ledger entry. In-app updates run the INSTALLED `install.sh`, so the first update to a version with this logic still runs the old installer: only the saved `helixscreen.env` line is honored there (the new init script reads it) |
| **Install dir** | `/usr/data/helixscreen` |
| **Init script** | `/etc/init.d/S99helixscreen` |
| **Previous UI** | `/etc/init.d/S99guppyscreen` for `simple_af`; on `guilouz` and `stock_klipper` the generic loop stops and records `S*guppyscreen*` |

### x86: Desktop Window or Kiosk (`x86`, `x86-desktop`)

An x86_64 box can take either of two packages: the **kiosk** (`helixscreen-x86-*`, DRM/fbdev,
a systemd service that takes over the screen, everything above) or the **desktop** build
(`helixscreen-x86-desktop-*`, SDL, an app window beside the user's own desktop). The choice is
made once, at the first install, by `resolve_x86_flavour` (`scripts/lib/installer/desktop.sh`),
and on "desktop" it sets `platform=x86-desktop`, so every later `case "$platform"` dispatches
on it: the download name, install paths, permissions, ELF check and uninstall all follow.
Steps that must skip the desktop test `[ "${platform:-}" = "x86-desktop" ]` directly rather than
through a predicate function, because three installer-flow test harnesses stub every function
to return 0.

**Resolution, first match wins** (`X86_FLAVOUR_REASON` records which, and the plan's Mode row
prints it):

| # | Condition | Flavour |
|---|-----------|---------|
| 1 | Not x86 | unchanged; `--desktop`/`--kiosk` exit 1 |
| 2 | `--desktop` or `--kiosk` (both together: refused at parse) | the flag |
| 3 | `HELIX_SELF_UPDATE=1` (the app updating itself) | kiosk: only the kiosk app self-updates |
| 4 | A provable desktop install **and** a kiosk install | exit 1, asking for a flag |
| 5 | A provable desktop install | desktop |
| 6 | A kiosk install: the service unit or init script, or a `bin/helix-screen` under a kiosk root that is not a desktop payload | kiosk |
| 7 | The package beside the installer is an `x86-desktop` or `x86` build | that package's flavour |
| 8 | `--uninstall` with nothing found | kiosk (the unchanged sweep) |
| 9 | Running as root | kiosk: a desktop install refuses root |
| 10 | No desktop present (`_in_graphical_session`, or a display manager active or enabled) | kiosk |
| 11 | `--update`, `--dry-run`, `--yes`, or no terminal to answer | desktop, inferred |
| 12 | Otherwise | asks `Run HelixScreen in a window on this desktop? [Y/n]`; end of input exits with nothing changed, since "no" takes over the screen |

**Proof of ownership.** A desktop install is recognized by its payload, not its path:
`desktop_payload_is_ours` needs `bin/helix-screen` and a release_info.json naming
`helixscreen-x86-desktop.zip`; `desktop_root_is_ours` adds a real directory named
`helixscreen`, reached through no symlink and not `$HOME`. Every removal (`--uninstall`,
`--clean`) goes through it, and a fresh install refuses a directory at the root that fails it.
No home-relative path is on `HELIX_INSTALL_DIRS`, whose sweep removes without checking.

| Setting | Value |
|---------|-------|
| **Install dir** | `${XDG_DATA_HOME:-$HOME/.local/share}/helixscreen`; never `~/helixscreen`, which collides with git clones and `$KLIPPER_HOME/helixscreen`. A path needing quotes (space, glob, `$`) is refused; `INSTALL_DIR` is ignored with a warning |
| **Privileges** | None. Root is refused; `SUDO` is empty and the plan has no sudo row |
| **Service** | None, and no autostart entry. A freedesktop entry at `~/.local/share/applications/helixscreen.desktop` |
| **Skipped** | Libraries, competing-UI takedown, service, permission rules, Moonraker, KIAUH, recovery, ALSA, printer seeding |
| **Install log** | `${XDG_STATE_HOME:-~/.local/state}/helixscreen/helixscreen-install.log`, through `INSTALL_LOG_DIR` |
| **Updates** | The app only announces them (Install Update opens the release page, and `UpdateChecker::start_download()` refuses on this build); `install.sh --update` finds the install and keeps `config/` |
| **Uninstall** | `uninstall_desktop`: the root after the ownership proof, its `.old` backups, the menu entry when it launches this root, the install log. Nothing outside the user's home |

Tests: `tests/shell/test_x86_desktop_flavour.bats`, and `tests/shell/test_installer_given_package.bats` for an archive or package handed to the installer.

### K2 / Other Platforms

K2 is fully detected by `detect_platform()` (which echoes `k2`), alongside `cc1`, `ad5m`, `ad5x`, `k1`, `snapmaker-u1`, `m1`, `pi`, `pi32`, and `x86`.

---

## KIAUH Integration

[KIAUH](https://github.com/dw-0/kiauh) (Klipper Installation And Update Helper) is the standard tool for managing Klipper ecosystem components.

### Extension Structure

The KIAUH extension lives in `scripts/kiauh/helixscreen/` and consists of three files:

**`metadata.json`** -- Extension metadata for KIAUH's menu system:
```json
{
  "metadata": {
    "index": 14,
    "module": "helixscreen_extension",
    "maintained_by": "prestonbrown",
    "display_name": "HelixScreen",
    "description": ["Modern touchscreen interface for Klipper..."],
    "repo": "https://github.com/prestonbrown/helixscreen",
    "updates": true
  }
}
```

**`__init__.py`** -- Constants and install directory detection:
- `HELIXSCREEN_INSTALLER_URL` -- URL to the bundled `install.sh`
- `find_install_dir()` -- Scans platform-dependent paths for existing installation

**`helixscreen_extension.py`** -- `BaseExtension` subclass with three operations:
- `install_extension()` -- Downloads and runs `install.sh`
- `update_extension()` -- Runs `install.sh --update`
- `remove_extension()` -- Runs `install.sh --uninstall`

### How the Extension Gets Installed

During installation, `install_kiauh_extension()` in `lib/installer/kiauh.sh`:

1. Calls `detect_kiauh_dir()` to find `~/kiauh/kiauh/extensions/` or `/home/*/kiauh/kiauh/extensions/`
2. If KIAUH is found and extension source files exist in the release package (`$INSTALL_DIR/scripts/kiauh/helixscreen/`)
3. Copies `__init__.py`, `helixscreen_extension.py`, and `metadata.json` to the KIAUH extensions directory
4. Installs by default when KIAUH is detected; `--skip-kiauh-registration` opts out
5. On updates, silently updates the extension files

### Updating the KIAUH Extension

When modifying the extension:

1. Edit files in `scripts/kiauh/helixscreen/`
2. The extension files are included in release archives and auto-updated during `--update`
3. Run the KIAUH extension bats tests to verify structural correctness

### Important: metadata.json Structure

The `metadata` top-level key is **required** (GitHub issue #3 was caused by this being missing). The bats tests validate this structure to prevent regressions.

---

## Moonraker Update Manager Integration

The installer configures Moonraker to enable one-click updates from Mainsail/Fluidd web UIs.

### What Gets Configured

1. **`[update_manager helixscreen]` section** appended to `moonraker.conf`, unless one is already there or in a file moonraker.conf pulls in with `[include]` (`update_manager_stanza_files`, the same walk `helix_print_conf.sh` uses for `[helix_print]`). An existing stanza has its `path:` and `channel:` synced, and an old `type: git_repo`/`type: zip` one is migrated, in whichever file holds it. A stanza in a firmware mod's files is never edited (`conf_left_to_mod` warns and leaves it). The stanza always names `channel: stable`; see [Listed on Stable only](#listed-on-stable-only):
   ```ini
   [update_manager helixscreen]
   type: web
   channel: stable
   repo: prestonbrown/helixscreen
   path: /home/biqu/helixscreen
   ```

2. **release_info.json** written to `$INSTALL_DIR/` -- Moonraker `type:web` needs this to detect the installed version

3. **`moonraker.asvc`** -- HelixScreen added to Moonraker's service allowlist so it can restart the service after updates. Moonraker reads the allowlist only at startup, so when `ensure_moonraker_asvc` appends `helixscreen` it sets `_MOONRAKER_ASVC_CHANGED`, and the run restarts Moonraker once, together with any restart it needed for its own stanza edits (`scripts/lib/installer/moonraker.sh#ensure_moonraker_asvc`)

### Listed on Stable only

Moonraker picks the release to offer itself: `releases/latest` on its stable lane and the first entry of `releases?per_page=1` on beta, which is the newest release of every line, and it offers an update whenever that release's version differs from the installed one, downgrades included. A release without the `asset_name` the install names falls back to `assets[0]` (#2147). So `[update_manager helixscreen]` is listed only while the app follows Stable, on every platform (`update_manager_listed`):

- On beta or dev the installer switches the stanza off rather than removing it: every line of the section, from its header to its last option line, gets a `#~ ` prefix and the block closes with `#~ # end [update_manager helixscreen]` (`update_manager_off_awk`). Only a block of exactly that shape is switched back on or removed (`update_manager_on_awk`), never a user's own commented-out lines. A `#~ [update_manager helixscreen]` header without a whole block around it (`update_manager_damaged_off_files`) is left exactly as it is, and the installer says so and adds no stanza beside it, rather than leave a dead copy next to a new one. Moonraker and the web UIs ignore it while the file keeps its place and exact text. Where every gate passes and no stanza exists yet, it adds one switched off. An old `type: git_repo`/`type: zip` stanza is migrated to `type: web` first, as on stable. On stable it switches an off stanza back on before the usual sync. A gate that blocks the stanza (no `asset_name` support, `payload_updater_blocker`), and uninstall, remove both forms.
- The app does the same when its channel changes: `src/update/update_checker_moonraker.cpp#sync_moonraker_channel_with` switches the stanza off on Beta or Dev and back on, held to `channel: stable`, on Stable, then restarts Moonraker when the entry Moonraker has loaded disagrees (`restart_moonraker_for_channel`, from `machine.update.status`). While a job holds the machine it writes and restarts nothing and runs again when the job ends. It never creates one, so it cannot list a stanza the installer judged unsafe. It edits only a stanza whose `path:` is this install (a leading `~` read with the app's own home, as Moonraker's `expanduser()` reads it with its user's; Moonraker expands no `$HOME`), and where a firmware mod owns moonraker.conf (`firmware_mod_owns_moonraker_conf`), only in `user.moonraker.conf`. While updates are managed outside the app (`HELIX_DISABLE_AUTO_UPDATES`, or a firmware's own package) it edits nothing: whatever updates HelixScreen there, such as FLSUN_Updater's `flsun_updater_plugins.conf` entry, owns the stanza, and may be the only way that install updates.
- The two transforms are one format: `tests/fixtures/moonraker_stanza/` holds the installer's stanza on and off, and both `tests/shell/test_moonraker_config.bats` and the `[2147]` unit tests check against it.
- Both sides read the channel the same way: an unknown stored value is Stable (`resolve_update_channel` through `helix_effective_channel`, and `UpdateChecker::effective_channel`, both pinned by `tests/fixtures/update_channel_mapping.tsv`), so an installer run and the app never switch the stanza back and forth.

### Config Survival on Updates

Moonraker's `type: web` updater moves any `persistent_files` entries aside, `shutil.rmtree`s the install directory, extracts the zip and moves the saved entries back. `persistent_files` is read for `type: web`, but entries match only top-level names of `path:`: there are no globs and a nested entry such as `config/settings.json` never matches. The release zip ships a top-level `config/`, so listing `config` would restore the saved directory to `config/config` after extraction. The installer therefore writes no `persistent_files` and removes one from an existing stanza (`cleanup_unsupported_options`, which also drops `managed_services` and `install_script`, options a `type: web` stanza does not read). Config is preserved by three layers:

1. **Config symlinks** -- user-owned files live in `printer_data/config/helixscreen/` (outside the managed path) and `$INSTALL_DIR/config/<file>` are symlinks into it (`setup_config_symlink`). `rmtree` unlinks the symlinks and leaves the targets. After the zip extracts, `config/restore-user-config.sh` re-creates the symlinks (`restore_config_symlinks`) and the platform hooks file (`restore_platform_hooks`). It runs from `refresh-service-units.sh` on systemd (update watcher and every service start), from `config/helixscreen.init` `start` on SysV and procd platforms (the K2 procd shim delegates to that init script), and from the app itself at every start on a deployed layout when no service manager restarts the service (`HELIX_SERVICE_RESTARTS` unset): `src/application/application_bootstrap.cpp#init_config` runs it (`UpdateChecker::run_restore_user_config`, bounded at 10 s) before `Config::init` reads `settings.json`. A copy in any other directory, while the host's service definitions name another live install, never runs it (`src/update/install_provenance.cpp#is_printers_install`). After a Moonraker update `helix-watchdog` starts the extracted binary directly, which would otherwise run on the zip's packaged config until the next service start; because the starting binary runs it, an update from a version without this call is covered too. After an init-script start it is a second, idempotent run. The init script exports `HELIX_PD_HELIX_DIR` for it; an init script installed before that export leaves the script's own search to find printer_data, which relinks to the wrong one only where the recorded directory is not the search's first hit, a layout no shipping SysV platform has. The init script copy in `/etc/init.d` is installed by the installer, so a printer picks the call up on its next installer run. Which files and directories qualify is `HELIX_USER_CONFIG_FILES` / `HELIX_USER_CONFIG_DIRS`; the installer and `restore-user-config.sh` each carry a copy, and `tests/shell/test_state_ledger_survival.bats` fails when they differ.

   **Z-Mod (AD5X, AD5M) has no printer_data directory to link into**, and Z-Mod installs and launches HelixScreen itself at `/srv/helixscreen`, so neither `setup_config_symlink` nor our init script runs there. When the printer_data scan finds nothing and the install dir is `/srv/helixscreen`, `restore-user-config.sh` keeps the user files in `/srv/helixscreen-state/config` instead and links them the same way. It moves every real user file across, not only the runtime-only ones, copying before it links, never replacing a file already in the state dir, and logging each move with a timestamp. `scripts/helix-launcher.sh` runs it (`HELIX_RESTORE_ZMOD_ONLY=1`, which does nothing on any other layout) before it reads `helixscreen.env` or the platform hooks, because Z-Mod's `S80helixscreen` never calls it. Where each platform's user config lives is `storage.user_config_dir` in `assets/config/platforms.json`; `scripts/check_platform_manifest.py` reports one that is missing, inside the payload root, or unknown to the restore script (#2085).

   telemetry_device.json (the telemetry uuid and salt) is deliberately not a user config file: printer_data is listed by web UIs and pushed by config backups, often to public repositories. The app keeps it in the state root instead (`app_get_state_root()`: the board's `storage.state_root`, else `/var/lib/helixscreen`, else `$HOME/.helixscreen`), outside both the install root and the Klipper config tree, and moves one left in `config/` there on first start.
2. **Rolling backups** -- `Config::save()` maintains backups in `/var/lib/helixscreen/` (systemd `StateDirectory`) and `$HOME/.helixscreen/` (fallback). `Config::init()` restores from these when the config file is missing, and when it is the packaged default (no `config_version`) while a backup has one, unless the installer's fresh-install marker sits beside it. The packaged `helixscreen.env` is not replaced: its backup is restored only when the file is missing.
3. **SysV init script** -- On BusyBox systems (K1, AD5M) where systemd isn't available, the init script exports `HOME=/root` and creates `/var/lib/helixscreen/` so backup paths are persistent (not volatile `/tmp/`).

The uninstall ledgers (disabled services, Klipper includes, settings seeds, camera migration, K2 camera and K2 nginx markers) are in `HELIX_USER_CONFIG_FILES`, so they survive too. They are never seeded: a ledger that was not written stays absent, because its presence is what uninstall reads as "this was done". The steps that write them run after `setup_config_symlink`, so `main` calls it a second time (`quiet`) to relocate them. `restore_config_symlinks` also moves a real dotfile ledger (and pending_remap.json, which no zip ships) into printer_data when none exists there, which migrates an install that predates the relocation on its next service start. Uninstall finds a ledger with `_ledger_path`, which prefers the install dir and falls back to the printer_data copy, and removes it through `remove_state_file`, which deletes the printer_data target as well as the link.

The restore finds printer_data from a record the installer writes: `HELIX_PD_HELIX` in the installed init script (set beside `DAEMON_DIR`) and a `# HELIX_PD_HELIX=` line in `helixscreen.service` (read back by `refresh-service-units.sh` before it re-templates the unit). Only an install that predates the record falls back to scanning the known Klipper homes. When a real file in the install dir differs from its printer_data copy, printer_data always wins. The real file is kept as `<name>.pre-restore` (an earlier one rotates to `.pre-restore.1`) only if it is newer than the release marker file, meaning something wrote it after the zip was extracted; otherwise it is the packaged copy and is dropped. A line-oriented ledger present in both places is merged line by line instead. Every decision is logged to the syslog with `logger -t helixscreen`. A template `helixscreen.init` that a web update put in place on a U1 (where it runs from the install dir) adopts its own install dir when the default one has no binary.

### Migration

The installer detects old `type: git_repo` and `type: zip` configurations and auto-migrates them to `type: web`, cleaning up the sparse clone directory.

### moonraker.conf Discovery

`find_moonraker_conf()` (`scripts/lib/installer/moonraker.sh#find_moonraker_conf`) answers the file the installer may write, in this order:
1. On a verified mod host, the user conf the payload contract names (`HOST_MOONRAKER_USER_CONF`)
2. `moonraker.conf` in the platform's config dir: `KLIPPER_CONFIG_DIR` when a firmware declares one (COSMOS), else `<KLIPPER_HOME>/printer_data/config`
3. The conf the running Moonraker loads, from its command line
4. Static fallbacks (`MOONRAKER_CONF_PATHS`): `/home/pi/...`, `/home/biqu/...`, `/home/mks/...`, `/root/...`, `/opt/config/...`, `/usr/data/...`

**A mod's own conf is never the answer.** Each candidate goes through `moonraker_conf_answer`: a conf inside a mod's tree (`host_path_is_mod_owned`) answers the `user.moonraker.conf` it `[include]`s instead (`mod_user_moonraker_conf`, resolved beside the conf as given, the way Moonraker resolves it), and nothing when it includes none. This is what keeps Z-Mod's AD5X working: Z-Mod keeps its git tree at `/usr/data/zmod/zmod` (found by its entry script, `<zmod tree>/.shell/zmod.sh`, and recorded in `HOST_ZMOD_ROOT`; `/usr/data/zmod` is a canonical mod root) and links its `moonraker.conf` from there into the config dir. A stanza written into that file marks Z-Mod's tree modified, and Moonraker then refuses to update Z-Mod. When the user conf is the target, the stanza search starts at the mod's conf (`mod_conf_including_user_conf`), so a stanza an earlier install appended there is found; it is left in place, and `warn_mod_conf_stanza` names the blocked mod updates and prints the `git checkout` that restores the file. Moonraker merges a section across files and rejects a repeat only within one file, so the two copies coexist. A stanza the mod's plugin manager declared in a file its conf includes (Z-Mod's `mod_data/extra_plugins.moonraker.conf`: `type: web`, `path: /srv/helixscreen`, `persistent_files`) is the mod's, found by content: `mod_declared_stanza_files` is any stanza file the mod's conf reaches that is neither the user conf nor in the mod's tree. It is never edited, and when its `path:` is this install (`mod_declared_stanza_covering_install`) the installer adds no stanza of its own and removes one of ours from an earlier install, in either form, so Moonraker reads one entry. A mod entry for another path covers nothing and ours stays. The mod's entry always names `channel: stable`, so on beta or dev it stays listed in Mainsail and Fluidd; the screen's channel switch cannot unlist it. `HOST_MOD_ROOT` stays the Forge-X tree: `detect_mod_flavor`, the payload contract and the Forge-X flows key on it.

### Skipped Platforms

A standalone AD5M install (Klipper Mod, a Forge-X `--standalone` or legacy root) gets no
update_manager stanza: its updater path, restart and user-config layout are unverified. A
Forge-X payload install is gated by `payload_updater_blocker` instead
([Moonraker updates of a payload](#moonraker-updates-of-a-payload)).

---

## Remote Screen nginx Route

`remote_screen.sh` (prestonbrown/helixscreen#1825) puts the app's built-in screen server behind the web UI's nginx where nginx fronts Moonraker. `install_remote_screen_route` runs on every platform, after the camera step, and inserts two locations into every `server {}` block that proxies Moonraker (a `location /websocket`, or a `proxy_pass` to port 7125 or to an `upstream` in the same file that points there):

- `location /helixscreen/screen/` proxies to `127.0.0.1:7130` with `proxy_set_header Host $http_host` (the app's touch endpoint rejects an `Origin` that differs from `Host`), no buffering and no access log;
- `location = /helixscreen/screen-auth` is the `auth_request` subrequest, sent to Moonraker's `/access/user` through the same upstream the block already uses (`127.0.0.1:7125` when none can be read). It forwards the browser's `Host` (`proxy_set_header Host $http_host`): Moonraker's trusted-client check refuses a `Host` that is not one of its own names or addresses, and without the line nginx sends the upstream's name (`apiserver`, `127.0.0.1:7125`) and every request answers 401 (#2453). A browser on a rebound domain sends its own `Host` and is refused as it is on Mainsail. Whoever Moonraker would let send G-code may view and control.

It edits `HELIX_NGINX_CONF` (default `/etc/nginx/nginx.conf`) and every file in `HELIX_NGINX_SITES_DIR` (default `/etc/nginx/sites-enabled`, where MainsailOS and KIAUH put the `mainsail`/`fluidd` sites). Every inserted line ends in `# helix-managed-remote-screen`. Each file goes through `_nginx_edit_validated` in `camera.sh`, the same helper the K2 `/webcam/` tuning uses: back up outside the nginx tree, write, `nginx -t`, reload; a rejected file is restored byte for byte and any file already edited in that run has its tagged lines stripped, so the configs are all-or-nothing.

Only after nginx accepts the block does it write `config/.remote_screen_route` (contents `/helixscreen/screen/`) and the marker `config/.nginx_remote_screen`, both in `HELIX_USER_CONFIG_FILES`. The app binds `127.0.0.1` when the route file exists and binds the LAN with pairing when it does not, so every skip leaves the app in LAN mode. It skips, with a log line and no edit, when the marker exists, when nginx is not installed, when `nginx -V` lacks `http_auth_request_module`, when no server block proxies Moonraker, when Moonraker answers `GET /access/user` with anything but 200 or 401 (without an `[authorization]` section it is a 404, which `auth_request` would turn into a 500 on every request while the route file kept the app off the LAN), and when the firmware serves the screen itself (the deployed hooks file, `<install>/platform/hooks.sh`, defines `start_remote_screen`, as `assets/config/platform/hooks-snapmaker-u1.sh` does).

`remove_remote_screen_route` (uninstall) strips the tagged lines from the same set of files when the marker exists and reloads nginx, deletes the route file and the marker, and sends `DELETE /server/webcams/item?name=HelixScreen%20Screen` to Moonraker (best effort) in case the app never ran to remove its webcam.

A rerun of the installer adds the `Host` line and the mount's redirect to a route an older installer wrote (`_remote_screen_upgrade_route`). An in-app update on a systemd host runs under `NoNewPrivileges` and cannot write `/etc/nginx`, so `config/refresh-service-units.sh` (root, on every update and service start) calls `config/refresh-remote-screen-route.sh`, which adds the `Host` line to each tagged auth block that lacks one, runs `nginx -t`, reloads, and puts a rejected file back as it was. Both drop an untagged `Host` line from that block: most nginx versions send both, Moonraker answers two `Host` headers with 400, and `auth_request` turns that into a 500.

## Uninstaller

The uninstaller (`uninstall.sh`, bundled from `lib/installer/uninstall.sh` and its dependencies) reverses the installation. On x86 it runs `resolve_x86_flavour` first and, for a desktop install, removes only that (see [x86: Desktop Window or Kiosk](#x86-desktop-window-or-kiosk-x86-x86-desktop)); `--desktop`/`--kiosk` pick one when both are installed. Everywhere else:

1. **Stop service** -- systemd or SysV, plus kill remaining processes (watchdog first to prevent crash dialog)
2. **Remove service** -- Delete systemd unit or init script
3. **Re-enable disabled services** -- Reads `config/.disabled_services` state file and re-enables each recorded entry
4. **Remove installation** -- Checks every known install path (`HELIX_INSTALL_DIRS` in `scripts/lib/installer/common.sh`: `/root/printer_software/helixscreen`, `/opt/helixscreen`, `/mnt/UDISK/helixscreen`, `/usr/data/helixscreen`, `/srv/helixscreen`, `/user-resource/helixscreen`, `/userdata/helixscreen`)
5. **Restore previous UI** -- Platform-specific:
   - Klipper Mod: Re-enable Xorg and KlipperScreen
   - K1: Re-enable GuppyScreen
   - ForgeX: Full cleanup via `uninstall_forgex()` (restore display mode, unpatch screen.sh, remove logged wrapper, re-enable GuppyScreen/tslib)
6. **Remove caches** -- `cache/` and `logs/` under every declared state root (`HELIX_STATE_DIRS` in `scripts/lib/installer/common.sh`, mirroring `kStateRoots` in `include/helix_install_roots.h`), plus the legacy in-payload locations, temp files, PID files
7. **Remove Moonraker section** -- Strips `[update_manager helixscreen]` from moonraker.conf and every file it `[include]`s, except a firmware mod's files

### Disabled Services State File

The installer tracks what it disabled in `$INSTALL_DIR/config/.disabled_services`:
```
systemd:KlipperScreen
sysv-chmod:/etc/init.d/S80klipperscreen
sysv-chmod:/etc/init.d/S40xorg
systemd-enabled:klipper.service
```

`systemd-enabled` is the one entry for a unit the install turned *on*. Some vendors ship `klipper.service` disabled and let their screen client start Klipper (WonderMaker's `makerbase-client`), so when a screen UI was taken down and Klipper is running from a disabled unit, `enable_klipper_at_boot` enables it. Uninstall disables it again: that client scans the CAN bus at boot for toolheads Klipper has not claimed, so Klipper must not start before it.

The uninstaller reads this file and reverses each action (systemd enable, systemd disable for `systemd-enabled`, chmod +x). It is in `HELIX_USER_CONFIG_FILES`, so it lives in `printer_data/config/helixscreen/` and survives zip updates through the config symlink.

---

## Release Download System

### R2 CDN (Primary)

Downloads go through `releases.helixscreen.org` (Cloudflare R2 bucket):

1. Fetch `<channel>/manifest.json` (`stable`, `beta` or `dev`) for the latest version and per-platform download URLs; `signature.sh` checks its signature
2. Download the platform-specific archive from R2

### GitHub Releases (Fallback)

If R2 is unavailable or returns a corrupt file:

1. Query `api.github.com/repos/.../releases/latest` for the tag name
2. Download from `github.com/.../releases/download/{version}/{filename}`

### Plain-HTTP Mirror (Last Resort)

`dl.helixscreen.org` (`server/dl-worker`) serves the same R2 bucket over plain HTTP: manifests, the release zips under `releases/<version>/`, and the tarballs of releases from before the zip-only ones. The installer asks it for the `.zip` first, then the `.tar.gz`. Hashes fetched from it detect corruption but cannot prove authenticity, and an archive with no published hash is refused over this transport.

### HTTPS Capability Check

On embedded platforms (AD5M), BusyBox wget does not support HTTPS. `check_https_capability` tests python's `ssl`, then curl, then wget. Without HTTPS, `download_release` asks the mirror first (zip, then tarball) and tries the CDN and GitHub candidates only after it, since the probe tests github.com and a host that cannot reach GitHub may still reach the CDN; when even that fails, `get_latest_version` prints step-by-step manual install instructions with `scp` commands.

### Architecture Validation

After extraction, `validate_binary_architecture()` reads the ELF header (first 20 bytes) to verify:
- ELF magic bytes
- ELF class (32-bit vs 64-bit)
- Machine type (ARM vs AARCH64)

This prevents installing a Pi binary on AD5M or vice versa. `x86` and `x86-desktop` share the x86_64 expectation; what tells the two payloads apart is the payload's release_info.json, checked in `extract_release` for a desktop install.

---

## Shell Test Infrastructure (bats)

The installer's tests are the bats files in `tests/shell/`, which also cover the launcher, packaging and deploy scripts.

### Running Tests

```bash
# Run all shell tests
bats tests/shell/

# Run a specific test file
bats tests/shell/test_platform_detection.bats

# Run with verbose output
bats --verbose-run tests/shell/test_platform_detection.bats
```

### Test Organization

| Test File | Coverage |
|-----------|----------|
| `test_platform_detection.bats` | Pi 32/64-bit detection, AD5M/K1 identification |
| `test_platform_hooks.bats` | Platform hook deployment |
| `test_pi_install_path.bats` | Pi install directory auto-detection cascade |
| `test_user_detection.bats` | Klipper user detection (systemd, process, printer_data, well-known) |
| `test_forgex_boot.bats` | ForgeX boot patches, screen.sh, logged wrapper |
| `test_arch_validation.bats` | ELF header parsing, architecture mismatch detection |
| `test_download_validation.bats` | Archive validation, HTTPS capability |
| `test_r2_installer.bats` | R2 CDN manifest parsing, fallback to GitHub |
| `test_extract_release.bats` | Extraction, atomic swap, rollback |
| `test_release_packaging_make.bats` / `test_release_packaging_artifacts.bats` | Release archive structure |
| `test_service_install.bats` | systemd/SysV service installation |
| `test_service_template.bats` | Service template placeholder substitution |
| `test_moonraker_config.bats` | update_manager section add/remove/migrate |
| `test_moonraker_paths.bats` | moonraker.conf discovery across platforms |
| `test_config_symlink.bats` | printer_data config symlink creation |
| `test_uninstall.bats` | Full uninstall flow, cache cleanup, UI restore |
| `test_disabled_services.bats` | Service disable/re-enable state tracking |
| `test_requirements.bats` | Command checking, disk space, init system detection |
| `test_detect_tmp_dir.bats` | Temp directory selection with space checking |
| `test_kiauh_extension.bats` | KIAUH metadata.json structure, Python syntax |
| `test_kiauh_installer.bats` | KIAUH extension install/update logic |
| `test_klipper_check.bats` | Klipper/Moonraker ecosystem pre-flight |
| `test_monolithic_installer.bats` | Bundled install.sh/uninstall.sh structural checks |
| `test_helix_launcher_e2e.bats` / `_env` / `_nice` / `_respawn` | Launcher script, env file sourcing, watchdog |
| `test_generate_manifest.bats` | Release manifest generation |
| `test_no_echo_ansi.bats` | No raw ANSI in echo (BusyBox compat) |
| `test_code_lint.bats` | Fixture tests of the tree-wide code lints (`scripts/code_lint.sh`) |
| `test_resolve_backtrace.bats` | Backtrace symbol resolution |

_The table above is a subset._

### Test Helpers

`tests/shell/helpers.bash` provides shared utilities:

- **`mock_command`** -- Create a mock executable that outputs specific text
- **`mock_command_fail`** -- Create a mock that exits non-zero
- **`mock_command_script`** -- Create a mock with custom shell logic
- **`setup_mock_pi`** -- Create temp directory structure mimicking a Pi system
- **`create_fake_elf`** / **`create_fake_arm32_elf`** / **`create_fake_aarch64_elf`** -- Generate minimal ELF headers for architecture validation tests
- **`SUDO=""`** -- Exported no-op for tests that call `$SUDO`
- **`HELIX_INSTALL_VERBOSE=1`** -- Exported so `log_info` and command output reach the screen, where `run`/`assert_output` can see them
- **`HELIX_TTY_DEVICE`** -- Set to a nonexistent path so the `Continue?` prompt never reads a real terminal
- Logging stubs (`log_info`, `log_warn`, etc.) suppressed during tests
- End-to-end golden transcripts of whole installer runs live in `tests/shell/fixtures/install_transcripts/`

### Writing New Tests

Pattern for a new test file:

```bash
#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Reset globals
    unset _HELIX_MYMODULE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/mymodule.sh"
}

@test "my function does the right thing" {
    result=$(my_function "arg")
    [ "$result" = "expected" ]
}

@test "my function handles errors" {
    run my_function "bad_arg"
    [ "$status" -ne 0 ]
}
```

Key patterns:
- Use `WORKTREE_ROOT` (not hardcoded paths) so tests work in git worktrees
- `unset _HELIX_*_SOURCED` before sourcing modules to reset source guards
- Use `$BATS_TEST_TMPDIR` for temp files (auto-created, auto-cleaned)
- Mock system commands by prepending `$BATS_TEST_TMPDIR/bin` to `$PATH`

---

## Developer Guide: Adding Platform Support

### Step 1: Platform Detection

Add a new case in `detect_platform()` in `scripts/lib/installer/platform.sh`. Detection must be reliable and specific -- avoid false positives on other ARM devices.

```sh
# In detect_platform():
if [ "$arch" = "aarch64" ] && is_my_platform; then
    echo "myplatform"
    return
fi
```

### Step 2: Install Paths

Add a case in `set_install_paths()`:

```sh
elif [ "$platform" = "myplatform" ]; then
    INSTALL_DIR="/path/to/helixscreen"
    INIT_SCRIPT_DEST="/etc/init.d/S90helixscreen"
    PREVIOUS_UI_SCRIPT="/path/to/previous/ui"
```

### Step 3: Platform Hooks (Optional)

If the platform needs runtime hooks (pre-start/post-start behavior), create `assets/config/platform/hooks-<platform>.sh` (the release ships it as `config/platform/`) and add the mapping in `install_platform_hooks()`.

### Step 4: Firmware-Specific Module (Optional)

For platforms with complex setup (like ForgeX), create a dedicated module lib/installer/myplatform.sh:
- Add source guard
- Implement install-time and uninstall-time functions
- Source it in `install-dev.sh` and add to the `bundle-installer.sh` module list

### Step 5: Tests

Create tests/shell/test_myplatform.bats covering:
- Platform detection (positive and negative cases)
- Install path configuration
- Any firmware-specific patching
- Uninstall/restore behavior

### Step 6: Check the Bundles

```bash
make installer    # build/installer/install.sh + uninstall.sh
```

### Step 7: Release Asset

Add the platform to the CI/CD build matrix so release archives are generated. Update the `write_release_info()` case statement in `moonraker.sh` with the asset name.

---

## Troubleshooting

### "HTTPS Download Not Available"

**Cause**: BusyBox wget on AD5M/K1 doesn't support HTTPS.

**Fix**: Download the archive on another computer and use `--local`:
```bash
scp -O helixscreen-ad5m.zip root@printer-ip:/data/
ssh root@printer-ip "sh /data/install.sh --local /data/helixscreen-ad5m.zip"
```

### "Architecture mismatch"

**Cause**: Wrong release archive for the platform (e.g., Pi binary on AD5M).

**Fix**: Ensure you download the correct platform variant. The installer validates ELF headers before proceeding.

### "Insufficient disk space"

**Cause**: The target filesystem needs at least 50MB free, plus temp space for extraction (twice the archive size plus 20MB).

**Fix**: Free space, or override the temp directory: `TMP_DIR=/path/with/space sh install.sh`

### "Failed to extract archive: no space left on device"

**Cause**: Temp directory ran out of space during extraction.

**Fix**: The installer tries multiple temp locations, picking the first with 100MB+ free.
The order is: a platform-declared staging root (`TMP_DIR_PREFERRED`, set by
`set_install_paths` -- the K2 declares `/mnt/UDISK/helixscreen-install`, since both `/opt`
and `/usr/data` are on its ~240MB root overlay), then a sibling of `INSTALL_DIR`, then
`$HOME`, then `/user-resource/`, `/data/`, `/mnt/data/`, `/usr/data/`, `/var/tmp/`, `/tmp/`.
Override with the `TMP_DIR=` env var.

Whatever wins is `rm -rf`'d when the installer exits, so every candidate -- including a
platform-declared one -- goes through the same name guard: the final path component must
contain `helixscreen-install`. The scratch dir is removed on **any** exit (EXIT/INT/TERM),
not just the success path; the older `ERR`-only trap was a bash extension that silently did
nothing under the ash/dash shells the embedded platforms run, which leaked the full download.

That trap only ever cleans the **current** run's scratch dir. Directories leaked by
*previous* installs are reclaimed separately: `cleanup_stale_cache_dirs()`
(`scripts/lib/installer/release.sh`) removes the paths a platform declares in
`STALE_CACHE_DIRS` — on the K2, the old `/usr/data/helixscreen/cache` thumbnail/gcode
location (the app now caches on `/mnt/UDISK`); on the AD5M, `/data/helixscreen/cache`,
whatever `migrate_state_root()` leaves there after carrying the state root to its
dot-prefixed `/data/.helixscreen` (a plainly named directory at `/data` top level shows in
Moonraker's print-file picker, because the vendor symlinks the whole partition in as the
gcodes root); plus installer scratch dirs like
`/usr/data/helixscreen-install` and `/opt/.helixscreen-install` left behind by pre-EXIT-trap
installers (one unit held a 60MB archive for two months). It runs after the service starts,
never touches the scratch dir this run is staging into, and applies the same shape of name
guard: a declared path is only removed when its final component is exactly `cache` or names
an installer scratch dir — never a top-level directory (the K2 `/mnt/UDISK` wipe incident).

### ForgeX: Screen flickers or goes blank after install

**Cause**: ForgeX display mode not set correctly, or screen.sh patches didn't apply.

**Fix**: Check display mode: `grep display /opt/config/mod_data/variables.cfg` -- should be `GUPPY`. Verify patches: `grep helixscreen_active /opt/config/mod/.shell/screen.sh`.

### Moonraker update_manager not working

**Cause**: Missing release_info.json, wrong section type, or service not in `moonraker.asvc`.

**Fix**:
1. Check release_info.json exists in install dir
2. Verify section is `type: web` (the updater migrates away from `git_repo`/`zip`)
3. Ensure `helixscreen` is in `printer_data/moonraker.asvc`
4. Restart Moonraker: `systemctl restart moonraker`

### Uninstall doesn't restore previous UI

**Cause**: The previous UI init script wasn't found or `config/.disabled_services` was deleted.

**Fix**: Manually re-enable the previous UI:
```bash
# ForgeX
chmod +x /opt/config/mod/.root/S80guppyscreen

# K1
chmod +x /etc/init.d/S99guppyscreen

# Klipper Mod
chmod +x /etc/init.d/S40xorg
chmod +x /etc/init.d/S80klipperscreen
```

### KIAUH extension not showing up

**Cause**: Extension files not copied to KIAUH's extensions directory.

**Fix**: Manually copy:
```bash
cp -r /opt/helixscreen/scripts/kiauh/helixscreen ~/kiauh/kiauh/extensions/
```

### "sudo: The 'no new privileges' flag is set, which prevents sudo from running as root"

**Cause**: The helix-screen systemd service has `NoNewPrivileges=true`. When a self-update is triggered from the UI, `install.sh` runs as a child of the service and inherits this restriction — `sudo` is fully non-functional.

**What this affects:**
- Chowning files to the klipper user (non-fatal, a warning is logged)
- Removing a root-owned stale `helixscreen.old` backup from a prior manual install

**Fix for root-owned stale backup:** Manually clean it up on the Pi before or after an update:
```bash
# Check what's root-owned
find ~/helixscreen* ! -user "$(id -un)" 2>/dev/null

# Remove it
sudo rm -rf ~/helixscreen.old
```

The installer handles this gracefully: if it cannot remove the stale `.old` directory, it renames the new backup to `helixscreen.old.TIMESTAMP` so the atomic swap can still proceed.
