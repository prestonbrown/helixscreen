# Installing HelixScreen on the Elegoo Centauri Carbon 2

> **Confirmed by one user so far.** HelixScreen runs on the built-in screen of a Centauri Carbon 2 Combo with CANVAS on COSMOS: setup, touch and a 20-minute print all worked. The HelixScreen team has not tested it. If something looks wrong on yours, tell us on [Discord](https://discord.gg/RZCT2StKhr).

The Centauri Carbon 2 (and the Centauri Carbon 2 Combo with its CANVAS four-color unit) can run HelixScreen the same way as the original [Centauri Carbon](install-cc1.md): flash the community [OpenCentauri COSMOS](https://docs.opencentauri.cc/klipper-conversion/cosmos/cosmos/) firmware, then install HelixScreen on top of it.

> **Easy installer:** the [easy installer](https://helixscreen.org/installer/) has not been tried on a Centauri Carbon 2. Install from a terminal, as below.

## Before You Flash COSMOS

- **COSMOS support for the CC2 is new.** It arrived in COSMOS 26.10.0, whose CC2 installers were withdrawn because of a case that could brick the printer; they returned in 26.10.1. Install 26.10.1 or newer, never a withdrawn installer.
- **Open-frame Centauri 2 owners, take care.** COSMOS 26.10.1 warns: "a bad batch has been identified of mainboards from Centauri 2 printers (Not Centauri Carbon 2) that will brick when installing COSMOS." If you have a Centauri 2 and could not recover a bricked board yourself, hold off, and check the [COSMOS releases](https://github.com/OpenCentauri/cosmos/releases) for a fix first.
- Follow the CC2 steps in the [COSMOS release notes](https://github.com/OpenCentauri/cosmos/releases) and the OpenCentauri [install guide](https://docs.opencentauri.cc/klipper-conversion/cosmos/install/): the CC2 installs from a `.zip.sig` file on a USB stick through the stock **offline updates** menu, which differs from the Centauri Carbon.
- **Keep `ELEGOO.txt`.** Flashing writes a backup of the printer's Elegoo credentials to the USB stick. You need it to go back to the stock firmware later. Keep a copy and don't share it.
- Stock Elegoo firmware can't run HelixScreen: it has no SSH, Klipper or Moonraker.

## Installing HelixScreen

Once COSMOS runs on the printer, the steps are the Centauri Carbon's: [Step 2: Install HelixScreen](install-cc1.md#step-2-install-helixscreen). The installer recognizes COSMOS and installs the Centauri Carbon build. Service control, logs, updating and uninstalling work as on the [Centauri Carbon](install-cc1.md#service-control-and-logs).

What was checked on that printer:

- the picture is the right way round, touch lines up and grays look gray;
- about 27 MB of memory was still free after a print.

A Centauri Carbon 2 without CANVAS has not been tried yet.

If HelixScreen doesn't start on the built-in screen, uninstall it as the Centauri Carbon guide shows, and run HelixScreen on a separate screen instead ([Remote Screen Setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device)).

## Getting Started

HelixScreen recognizes a Centauri Carbon 2 on COSMOS by the printer's own COSMOS configuration. If it picks the wrong model, change it in the [Printer Manager](printer-manager.md).

- **Slice with the COSMOS printer profile.** As on the Centauri Carbon, COSMOS stops the printer on Elegoo's stock start G-code.
- **Using OrcaSlicer?** Set your printer profile's **Printer Agent** to **Moonraker**, or your spools will not sync. See [Filament Sync with OrcaSlicer](orca-filament-sync.md#set-printer-agent-to-moonraker).
- **CANVAS:** on a Combo with CANVAS turned on in COSMOS, the four lanes appear in the Filament System panel. See [Elegoo CANVAS](filament.md#elegoo-canvas).

## See Also

- [Installing on the Centauri Carbon](install-cc1.md)
- [Supported printers](supported-printers.md#other-dedicated-builds)
- [Troubleshooting](../TROUBLESHOOTING.md)
