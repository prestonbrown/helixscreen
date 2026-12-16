# HelixScreen Installation Guide

This guide gets HelixScreen onto your printer's touchscreen, or onto a separate screen that controls your printer over the network. Start with [Where Will HelixScreen Run?](#where-will-helixscreen-run): each kind of setup has its own guide with the exact steps.

If you are a developer building from source, see [DEVELOPMENT.md](../devel/DEVELOPMENT.md) instead.

---

## Where Will HelixScreen Run?

| Your setup | Follow |
|------------|--------|
| A printer with its own touchscreen (Creality K1 and K2, Flashforge, Elegoo, QIDI, Snapmaker U1 and others). HelixScreen replaces the stock screen program | Your printer's guide in [Which printer are you installing on?](#which-printer-are-you-installing-on) |
| A Klipper computer with a touchscreen attached: a Raspberry Pi, BTT CB1/CB2 or Pad 7, or an x86 PC | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md) |
| A screen on its own, controlling a printer over the network: for a printer without a screen, one in another room, or one screen for several printers | [Remote Screen Setup](#remote-screen-setup-run-on-a-separate-device), then the guide for your device |
| An Android phone, tablet or TV | [Android](guide/install-android.md) |
| An iPhone or iPad | [iPhone and iPad](guide/install-ios.md) (beta, through TestFlight) |
| A BigTreeTech K-Touch | [K-Touch](guide/install-esp32.md) (beta firmware) |
| A Linux desktop or laptop, with HelixScreen in a window | [Linux Desktop](guide/install-linux-desktop.md) |
| A home server, NAS or Unraid box, with HelixScreen in a browser | [Docker](guide/install-docker.md) |

Rather not use a terminal? The [easy installer](#easy-installer-desktop-app) does many of these from your Windows, macOS or Linux computer.

---

## Quick Start

### Easy installer (desktop app)

If you would rather not use a terminal, the HelixScreen easy installer runs on a Windows, macOS or Linux computer. [Download it](https://helixscreen.org/installer/), switch your printer on, and open the app. It looks for printers on your network, shows the ones it knows how to handle, and walks you through the rest. It signs in to the printer over SSH, with a password or your SSH key. When it is not sure what a printer is, it stops and changes nothing, and it never installs an older version of HelixScreen over a newer one.

What it handles today is mostly updating printers that already run Klipper or a firmware mod:

| Printer | Guide |
|---------|-------|
| Raspberry Pi, BTT CB1/CB2 and other Klipper hosts | [Klipper host](guide/install-generic.md) |
| Creality K1 / K1C / K1 Max already on Simple AF or rooted | [K1 series](guide/install-k1.md) |
| Creality K2 / K2 Plus / K2 Pro | [K2 series](guide/install-k2.md) |
| QIDI Q2 / Max 4 / Plus 5 | [QIDI](guide/install-qidi.md) |
| Flashforge Adventurer 5M / 5M Pro on Forge-X | [Adventurer 5M](guide/install-ad5m.md) |
| BigTreeTech K-Touch (flashing the firmware over USB) | [K-Touch](guide/install-esp32.md#with-the-easy-installer) |

First installs on printers that need a firmware mod first (a K1 on stock firmware, the Adventurer 5M and 5X) are still to come. Until then, use the guide for your printer in [the table below](#which-printer-are-you-installing-on).

A printer the app recognizes but cannot handle sends you to [Printers the easy installer doesn't handle](guide/easy-installer-unsupported.md). macOS and Windows may warn the first time you open the app; the [download page](https://helixscreen.org/installer/) shows how to get past that.

### From the command line

> **Run these commands on your printer's host, not on your own computer.**
>
> SSH into the computer that runs Klipper: a Raspberry Pi, a BTT CB1/CB2/Manta or similar. On all-in-one printers (Creality K1 and K2, Flashforge Adventurer 5M, and the others in the table below), SSH into the printer itself as root.

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

The installer works out what kind of printer or computer it is on, shows you its plan, and asks before it changes anything. It runs under `sh` or `bash`, including the minimal BusyBox shell many printers ship.

Some printers have no `curl`, or no secure download support at all. Their install guides give a plain-HTTP download command instead, or a two-step method: download the release on your computer, copy it to the printer, and install it there.

**KIAUH users:** HelixScreen is also available as a KIAUH extension. Run `kiauh` and find HelixScreen in the extensions menu. When the installer finds KIAUH, it registers the extension for you.

After installing, the [setup wizard](guide/getting-started.md#first-time-setup) appears on the screen.

---

## Which printer are you installing on?

The command above works on every supported printer, but each family has its own prerequisites, install location, and service commands. Your printer's guide has all of them:

| Printer | Install guide |
|---------|---------------|
| Raspberry Pi, BTT CB1/CB2/Manta, x86 PC running Klipper | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md): from a terminal or with the easy installer |
| Creality K1 / K1C / K1 Max | [K1 Series Install](guide/install-k1.md): by hand (root access, then Simple AF or the Guilouz helper script) or with the easy installer |
| Creality K2 / K2 Plus / K2 Pro | [K2 Series Install](guide/install-k2.md): works on stock firmware |
| Flashforge Adventurer 5M / 5M Pro | [Adventurer 5M Install](guide/install-ad5m.md): needs the Forge-X (recommended), ZMOD or Klipper Mod firmware mod first |
| Flashforge Adventurer 5X | [Adventurer 5X Install](guide/install-ad5x.md): the ZMOD firmware mod installs and updates HelixScreen |
| Flashforge Creator 5 / Creator 5 Pro | The [Z-Mod wiki](https://wiki.zmod.link/C5PRO/): Z-Mod installs and updates HelixScreen itself. On [Reforge](https://github.com/Klipper4FlashForge/firmware), HelixScreen ships with the firmware |
| Elegoo Centauri Carbon | [Centauri Carbon Install](guide/install-cc1.md): needs the OpenCentauri COSMOS firmware, 26.07.0 or newer |
| Elegoo Centauri Carbon 2 | [Centauri Carbon 2 Install](guide/install-cc2.md): untested; needs OpenCentauri COSMOS with CC2 support |
| Creality Sonic Pad | [Sonic Pad Install](guide/install-sonicpad.md): needs the SonicPad-Debian firmware |
| QIDI Q2 / Max 4 / Plus 5 | [QIDI Install](guide/install-qidi.md): replaces QIDI's screen program. Read the QIDI Studio and cloud notice first |
| Snapmaker U1 | [Snapmaker U1 Install](guide/install-u1.md): stock firmware 1.2 or newer with Root access, or PAXX Extended Firmware |
| WonderMaker ZR Ultra-S | [ZR Ultra-S Install](guide/install-zr-ultra-s.md): stock firmware, HelixScreen 1.2 or newer. Read what the stock screen does in the background first |
| BigTreeTech K-Touch (standalone ESP32 screen) | [K-Touch Install](guide/install-esp32.md): beta firmware, flashed from your browser or over USB |
| A Linux desktop or laptop (HelixScreen in a window) | [Run HelixScreen in a Window on a Linux Desktop](guide/install-linux-desktop.md) |
| A home server, NAS or Unraid box (HelixScreen in a Docker container, used from a browser) | [Run HelixScreen in a Docker Container](guide/install-docker.md) |
| An Android phone, tablet or TV | [Android](guide/install-android.md) |
| An iPhone or iPad | [iPhone and iPad](guide/install-ios.md): beta, through TestFlight |

---

## Remote Screen Setup (Run on a Separate Device)

HelixScreen does **not** have to run on your printer. You can install it on another device with a display and have it control your printer over the network.

Choose this setup when:

- Your printer has no screen of its own, like many Vorons, RatRigs and other Klipper printers
- The printer is somewhere else: another room, a garage, a workshop
- You want one screen for several printers: the printer manager switches between every printer you add
- Your printer's own screen cannot be replaced (some QIDI models)

Good screen devices:

- A spare Raspberry Pi (3, 4, 5, Zero 2 W or CM4) with a touchscreen
- A Klipper pad or a small touchscreen PC
- A mini PC with an HDMI touchscreen
- Your Linux desktop or laptop, with HelixScreen in a window: see [Run HelixScreen in a Window on a Linux Desktop](guide/install-linux-desktop.md)
- An Android phone, tablet or TV: see [Android](guide/install-android.md)
- An iPhone or iPad: see [iPhone and iPad](guide/install-ios.md) (beta)
- A home server or NAS, with HelixScreen in a Docker container you open from a browser: see [Docker](guide/install-docker.md)
- A BigTreeTech K-Touch with the [ESP32 firmware](guide/install-esp32.md) (beta)

**How it works:** HelixScreen talks to your printer through Moonraker, Klipper's web API, which listens on port `7125` by default. It only needs to reach that port over the network.

**Steps:**

1. Install HelixScreen on the device that drives the display, not on the printer. A Raspberry Pi uses the [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md) steps; the device needs no Klipper of its own.
2. Make sure the device is on the same network as your printer. From the device, `ping <printer-ip>` should get replies.
3. In the setup wizard, at [Step 4: Moonraker Connection](guide/getting-started.md#connection), pick your printer from the discovered list or enter its IP address (for example `192.168.1.50`), not `localhost`. Leave the port at `7125` unless you changed it.
4. The wizard tests the connection, then reads your printer's hardware as usual.

> **Point it at Moonraker, not at Mainsail or Fluidd.** HelixScreen uses Moonraker's port (`7125`), not the web interface's. The screen device does not need Mainsail or Fluidd at all.

To change the printer's address later, go to **Settings > Connection > Host**. To add another printer, use **Settings > Connection > Printers**.

A remote screen controls the printer just like one on the printer. Only the things that need to run on the printer itself, such as taking over the printer's own panel, do not apply.

---

## After Installing

- **The setup wizard** appears on the screen the first time HelixScreen starts. [First-Time Setup](guide/getting-started.md#first-time-setup) walks through every step.
- **Updating:** **Settings > Updates** on the screen, Mainsail or Fluidd's update manager, or the installer with `--update`. [Upgrading](UPGRADING.md) has the details for every printer.
- **Every installer option**, the install log and installing a release you downloaded are in the [Installer Reference](guide/installer-reference.md).
- **Trying a beta:** see [Beta Releases](guide/beta-features.md).

---

## Uninstalling

`--uninstall` removes HelixScreen and turns your previous screen program back on (KlipperScreen, the printer's stock screen, and so on):

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --uninstall
```

It also removes HelixScreen's entry from Moonraker's update manager, its Moonraker plugin, its service and its caches. Your settings folder in Klipper's config (`printer_data/config/helixscreen/`) is left in place, so a later reinstall picks your settings up again. Delete that folder yourself if you want them gone.

Printers without `curl` have the installer inside the install folder; your printer's install guide has the exact command and any extra steps.

To remove HelixScreen without the installer, see [Uninstalling by Hand](guide/installer-reference.md#uninstalling-by-hand).

---

## Getting Help

If the install failed, read the [installer log](guide/installer-reference.md#installer-log) first. [Troubleshooting](TROUBLESHOOTING.md) covers connection, display and touch problems, and [Diagnostics](troubleshooting/diagnostics.md) shows how to send a debug bundle. Still stuck? Ask in the [HelixScreen Discord](https://discord.gg/RZCT2StKhr) or look through [GitHub Issues](https://github.com/prestonbrown/helixscreen/issues).

---

*Next: [User Guide](USER_GUIDE.md), to learn how to use HelixScreen*
