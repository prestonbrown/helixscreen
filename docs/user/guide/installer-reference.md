# Installer Reference

Everything the command-line installer can do, for when your printer's install guide is not enough: its options, its log, installing a release you downloaded, adding HelixScreen to Moonraker's update manager by hand, removing it by hand, and building HelixScreen into an SD card image.

---

## Installer Options

Add options after `sh -s --` when you pipe the installer, for example:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --update
```

When you run a downloaded copy of the installer, put them straight after it: `sh install.sh --update`.

| Option | What it does |
|--------|--------------|
| *(none)* | Installs the latest release for your update channel. If HelixScreen is already installed, it reinstalls over it and keeps your settings |
| `--update` | Updates an existing install and keeps your settings. Does not ask for confirmation |
| `--version v1.1.0` | Installs that version instead of the latest. A beta version (such as `v1.1.0-beta.9`) puts a new install on the Beta update channel, and an alpha version (such as `v1.2.0-alpha.5`) puts it on the Dev channel |
| `--clean` | Removes the existing install completely, including its settings, settings backups and thumbnail caches, then installs fresh. Asks first; the answer defaults to no |
| `--yes` or `-y` | Answers yes to that question. Needed for `--clean` when nothing can answer, for example a command run from a web console or from a script |
| `--dry-run` | Prints the plan and stops. Changes nothing, and exits with an error if a check would stop the install |
| `--verbose` or `-v` | Prints every detail line and command output as it happens |
| `--local FILE`, or the file name on its own | Installs from a release archive (`.zip` or `.tar.gz`) you already have, without downloading |
| `--uninstall` | Removes HelixScreen and turns your previous screen program back on. See [Uninstalling](../INSTALL.md#uninstalling) |
| `--desktop` | x86_64 Linux: installs HelixScreen as a window on this desktop, for your user only, with no root and no service |
| `--kiosk` | x86_64 Linux: installs HelixScreen as a service that takes over the whole screen |
| `--skip-kiauh-registration` | Does not register the KIAUH extension, even when KIAUH is installed |
| `--standalone`, `--payload-root PATH` | For printers running the Forge-X or Z-Mod firmware mod, which manage HelixScreen themselves. Your printer's install guide says when you need them |
| `--help` | Lists every option |

Three settings go in front of `sh` instead:

- `R2_CHANNEL=beta` installs from the Beta channel: `curl -sSL https://releases.helixscreen.org/install.sh | R2_CHANNEL=beta sh`
- `INSTALL_DIR=/path/to/helixscreen` picks the install folder on a Raspberry Pi or other generic Linux host. The last part of the path must contain `helixscreen`. Printers with a fixed install location ignore it.
- `HELIX_ALLOW_UNSIGNED=1` installs even when the release's signature can't be checked. Not recommended. A signature that is checked and does not match still stops the install. See [Update from a Terminal](../UPGRADING.md#update-from-a-terminal).

---

## Installer Log

Every run writes a full log to `~/printer_data/logs/helixscreen-install.log` (in the Klipper user's home), which Mainsail and Fluidd show in their log list. The previous run's log is kept as `helixscreen-install.log.1`. On a host without a `printer_data` folder, the log goes in a `logs` folder in HelixScreen's state folder beside the install. When an install fails, the failure message ends with `Full log:` and the exact path.

---

## Installing from a Downloaded Package

If you already downloaded a release from the [releases page](https://github.com/prestonbrown/helixscreen/releases), the installer can install exactly that release without downloading anything. Either name the archive:

```bash
sh install.sh helixscreen-pi.zip
```

(`--local helixscreen-pi.zip` does the same), or extract it and run the installer inside it:

```bash
unzip helixscreen-pi.zip -d helixscreen
./helixscreen/install.sh
```

The installer says `Installing the package next to this installer` and shows the package's version in its plan. If an extracted package was built for a different kind of printer or computer, it stops and changes nothing. Adding `--version` or `--update` makes it download from the internet instead.

A beta package (a version like `v1.1.0-beta.9`) puts a new install on the Beta update channel, so later updates stay on betas. An alpha package (a version like `v1.2.0-alpha.5`) puts it on the Dev channel the same way. If HelixScreen is already installed, the update channel you chose in the app is kept. Change it any time under **Settings > Updates > Update Channel**.

---

## Adding HelixScreen to Moonraker's Update Manager

The installer adds HelixScreen to Moonraker's update manager wherever it finds your `moonraker.conf` (Raspberry Pi and other generic Linux hosts, most all-in-one printers, and the Adventurer 5M on Forge-X; not the Adventurer 5M on Klipper Mod, and not printers where Z-Mod installs HelixScreen itself), listed while you follow the Stable channel. Open the update manager (Mainsail: **Machine**; Fluidd: **Settings**), find **HelixScreen**, and click **Update** when a new version is out.

If you installed by hand, or the installer could not find your `moonraker.conf`, add this section to it yourself, with `path` set to your install folder:

```ini
[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: ~/helixscreen
```

Keep `channel: stable`. Mainsail and Fluidd list HelixScreen only on the Stable channel: on Beta or Dev, HelixScreen switches this section off (its lines stay behind `#~ `) and you update from the screen, because Moonraker's beta updates would offer every HelixScreen line's newest release, older versions included. Do not add `install_script`, `managed_services` or `persistent_files`: Moonraker ignores the first two for this kind of entry and warns about them, and the third cannot keep your settings because the update replaces the whole install folder. Your settings are safe anyway, in `printer_data/config/helixscreen/`, and HelixScreen restarts by itself after the update.

Then restart Moonraker:

```bash
sudo systemctl restart moonraker
```

---

## Uninstalling by Hand

<details>
<summary>Generic Linux (systemd)</summary>

```bash
# Stop and remove the service and its update watcher
sudo systemctl disable --now helixscreen helixscreen-update.path
sudo rm -f /etc/systemd/system/helixscreen.service \
           /etc/systemd/system/helixscreen-update.path \
           /etc/systemd/system/helixscreen-update.service
# Sovol M1D only: the screen light switch
sudo systemctl disable --now helixscreen-backlight.path
sudo rm -f /etc/systemd/system/helixscreen-backlight.path \
           /etc/systemd/system/helixscreen-backlight.service
sudo /usr/bin/lcd_bl_ctrl 1
sudo systemctl daemon-reload

# Remove the install (check your actual path)
rm -rf ~/helixscreen
# Or, if it is in /opt:
sudo rm -rf /opt/helixscreen
```

Then delete the `[update_manager helixscreen]` section from `moonraker.conf`, and re-enable your previous screen program if you had one.
</details>

---

## For Image Builders: Preinstalling HelixScreen

This section is for people who build SD card images for Raspberry Pi and similar boards: a MainsailOS-style image, a board vendor's image, or a printer maker's factory image. It puts HelixScreen into the image while you build it, so the printer boots straight into HelixScreen with nobody running an installer.

The image needs Klipper and Moonraker installed first, with the user that runs them (often `pi`) already created. HelixScreen supports the 64-bit (`pi`) and 32-bit (`pi32`) Raspberry Pi OS images.

### With a CustomPiOS or MainsailOS build

HelixScreen ships a ready-made image module in its source repository: [scripts/custompios/helixscreen](https://github.com/prestonbrown/helixscreen/tree/main/scripts/custompios/helixscreen). It downloads the release for the image's architecture, adds the libraries HelixScreen needs, and installs it.

For a CustomPiOS build, copy that folder into your build's `src/modules/`, then add `helixscreen` to your `MODULES` line after the modules that install Klipper and Moonraker:

```bash
export MODULES="base(network,klipper,moonraker,mainsail,helixscreen)"
```

MainsailOS builds its images with CustoPiZer instead. In a fork of MainsailOS, copy the module's `start_chroot_script` to `modules/generic/56-helixscreen`, so it runs after Moonraker is installed.

By default the module installs the latest release. To pin a version, check the download, or let HelixScreen take the screen from KlipperScreen, set these in your build's config (for MainsailOS, as `export` lines in `modules/generic/files/00-config`):

```bash
HELIXSCREEN_VERSION="v1.2.0"         # a release tag; "latest" is the default
HELIXSCREEN_SHA256="<sha256 of the archive>"
HELIXSCREEN_OWN_DISPLAY="1"          # turn KlipperScreen off in the image
```

The module's README lists every setting. It needs HelixScreen 1.2 or newer.

### With your own build script

Mount the image's root filesystem (or work from the directory you build it in), download the release archive for its platform, take `install.sh` out of the archive, and run it against that directory. It runs as root, since it writes into the image:

```bash
unzip -p helixscreen-pi.zip install.sh > install.sh
sudo sh install.sh --target-root /mnt/image --platform pi --local helixscreen-pi.zip
```

Run it inside the image's chroot instead and the target root is `/`. Outside a chroot, the installer refuses `/` on a running system, so it can never install onto the machine you build on.

| Option | What it does |
|--------|--------------|
| `--target-root DIR` | The image's root filesystem |
| `--platform pi` or `pi32` | 64-bit or 32-bit Raspberry Pi OS |
| `--local FILE` | The release archive to install. Nothing is downloaded |
| `--user NAME` | The user that runs Klipper. Found from the image when you leave it out |
| `--own-display` | Turn KlipperScreen off in the image so HelixScreen owns the screen |
| `--dry-run` | Print what would be installed and change nothing |

### What happens at build time and at first boot

At build time the installer copies HelixScreen into the Klipper user's home folder, installs and enables its service, and adds HelixScreen to Moonraker's update manager in the image's `moonraker.conf`, so Mainsail and Fluidd can update it later. It starts nothing and never touches the machine you build on.

If the image has the libraries HelixScreen needs missing, it stops and prints the `apt-get install` line that adds them. Run that inside the image's chroot and try again.

On the printer's first boot, HelixScreen finishes the steps that need the real hardware and a running Moonraker, then starts. The setup wizard runs on the printer's own screen as it does after any install.

If the image also runs KlipperScreen, KlipperScreen keeps the screen unless you passed `--own-display`, and HelixScreen is installed but not started. Uninstalling HelixScreen on the printer later is the normal `--uninstall` from [Uninstalling](../INSTALL.md#uninstalling), and it turns KlipperScreen back on if the image install turned it off.
