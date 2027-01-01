# Installing HelixScreen on the WonderMaker ZR Ultra-S

> **Status:** Community. Installed and used by an owner, not checked by the HelixScreen team. Only the **ZR Ultra-S** (the model with the chamber heater) has been tried, on printer firmware System 1.1.13.

The ZR Ultra-S is a four-toolhead printer with a built-in 800x480 touchscreen. HelixScreen replaces the printer's own screen program and starts at boot. Some jobs that program does in the background stop with it, so read the next section before you install.

> **Which version?** The ZR Ultra-S needs HelixScreen **1.2.0-beta.1 or newer**. Version 1.1 runs on it too, but takes it for another printer and can't load or unload filament per toolhead. Until 1.2 is released, install it from the **Beta** update channel. See [Beta Releases](beta-features.md) for what a beta means.

> **Easy installer:** don't use the [easy installer](https://helixscreen.org/installer/) here. It has not been tried on this printer, and a new install with it gets the stable release, not the beta you need. Install from a terminal, as below.

## Read This First: What the Stock Screen Does in the Background

- **The end of a print.** The stock screen runs the printer's `PRINT_END` macro after each print. It turns off the heaters and fans and moves the toolhead away. Without it the heaters can stay on. See [Prepare the printer](#prepare-the-printer).
- **Starting Klipper.** The stock screen also starts Klipper at boot. See [Make Klipper start at boot](#make-klipper-start-at-boot).
- **Toolhead lights and case light.** The stock screen sets the color of each toolhead's light and switches the case light.
- **Air filter.** The stock screen turns the filter fan on for ABS prints. In the slicer, turn on air filtration in the filament profile instead.
- **Power-loss recovery** is not available.
- **Firmware updates** need the stock screen. You can [switch back for an update](#updating-the-printers-firmware).

## What You Need

- The printer on your network, with no print running.
- SSH access. It is on by default: user `t13dp`, password `TM88888`. The same password works for `sudo`.

## Prepare the Printer

The community project [wondermaker-zr-ultra-s-fixes](https://github.com/GHswitt/wondermaker-zr-ultra-s-fixes) changes the printer's macros so they work without the stock screen. Its README explains how to back up the printer and install the fixes. With them:

- `PRINT_END` can run from the slicer. Add the line `PRINT_END` at the end of the **machine end G-code** in your slicer's printer settings, and slice your files again.
- The toolhead lights and the case light work without the stock screen.
- **Load** and **Unload** appear for each toolhead in HelixScreen. The printer's original macros don't pick up the toolhead first, so with them HelixScreen shows **Pick up...** and **Park** instead, and you load filament by hand.

If you don't install the fixes, run `PRINT_END` yourself after every print, from HelixScreen's macro list or from Fluidd. Don't add it to the slicer: the original macro ends the print with an error there.

## Installing

1. From your computer, sign in to the printer:
   ```bash
   ssh t13dp@<printer-ip>
   # password: TM88888
   ```
2. Run the installer, from the Beta channel until 1.2 is released:
   ```bash
   curl -sSL https://releases.helixscreen.org/install.sh | R2_CHANNEL=beta sh
   ```
3. It shows what it will install and change, and asks `Continue? [Y/n]`. The plan should list `makerbase-client` under **Disable**: that is the stock screen program. The install takes several minutes.
4. HelixScreen appears on the screen. Follow the [setup wizard](getting-started.md#first-time-setup) and check that the printer is recognized as a WonderMaker ZR Ultra-S.

Do the next step before you restart the printer.

If you use OrcaSlicer, also set your printer profile's **Printer Agent** to **Moonraker**, or your spools will not sync. See [Filament Sync with OrcaSlicer](orca-filament-sync.md#set-printer-agent-to-moonraker).

### Make Klipper Start at Boot

Over SSH, check whether Klipper starts by itself:

```bash
systemctl is-enabled klipper
```

If the answer is `disabled`, turn it on:

```bash
sudo systemctl enable klipper
```

Without this, HelixScreen starts after a reboot but the printer stays "not ready".

[Fix 20](https://github.com/GHswitt/wondermaker-zr-ultra-s-fixes#20-klipper-starts-at-boot-without-the-vendor-touchscreen-program) of the project above does the same and also makes Klipper wait until the connection to the toolheads is up. It is not part of that project's installer, so follow its steps separately.

## Restarting and Logs

```bash
sudo systemctl restart helixscreen         # restart HelixScreen
sudo journalctl -u helixscreen -n 100      # its log
```

The installer's log is `helixscreen-install.log` in the printer's logs folder, so Fluidd lists it with the other logs.

## Updating HelixScreen

On the screen, use **Settings > Updates**. Fluidd doesn't list HelixScreen for updates, because the printer's Moonraker is too old for it. From a terminal, see [Updating HelixScreen](../UPGRADING.md).

## Updating the Printer's Firmware

Firmware updates are installed from the stock screen. Switch to it over SSH:

```bash
sudo systemctl disable klipper
sudo systemctl disable --now helixscreen
sudo rm -f /etc/systemd/system/makerbase-client.service.d/helixscreen-competing.conf
sudo systemctl daemon-reload
sudo systemctl enable --now makerbase-client
```

Keep the first line. The stock screen checks the toolheads when it starts. If Klipper starts at the same time, the check can miss some of them and replace your printer configuration.

The `rm` line removes a file that HelixScreen's installer added. That file keeps the stock screen from starting while HelixScreen is installed. If it is still there, the last command starts nothing and shows no error.

After the update, switch back:

```bash
sudo systemctl disable --now makerbase-client
sudo systemctl enable klipper
sudo systemctl enable --now helixscreen
```

An update can also undo the fixes from [Prepare the printer](#prepare-the-printer). Install them again if it did.

## Going Back to the Stock Screen

```bash
sudo systemctl disable klipper
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --uninstall
```

This removes HelixScreen and turns the stock screen back on. Klipper goes first for the reason given above. See [Uninstalling](../INSTALL.md#uninstalling) for what is kept.

## If Something Goes Wrong

- **The printer stays "not ready" after a restart:** see [Make Klipper start at boot](#make-klipper-start-at-boot).
- **The install failed:** read the [installer log](installer-reference.md#installer-log).
- **Anything else:** see [Troubleshooting](../TROUBLESHOOTING.md) or send a [debug bundle](settings/help-about.md#upload-debug-bundle).

## See Also

- [Supported Printers: WonderMaker ZR Ultra-S](supported-printers.md#wondermaker-zr-ultra-s): what works on this printer
- [Tool Changers](filament-tool-changers.md): picking up and parking toolheads
