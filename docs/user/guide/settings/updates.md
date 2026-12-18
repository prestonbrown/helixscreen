# Settings: Updates

**Settings > Updates** is where HelixScreen updates itself. Pick which releases you want, check for a new one and install it, all from the touchscreen.

On the Settings screen, the **Updates** row tells you where things stand: *Up to date*, the version waiting for you (for example *1.1.1 available*), *Checking…*, *Check failed*, or your installed version (such as *Version 1.1.0*) before the first check. On printers whose firmware updates HelixScreen, it reads *Managed by firmware*.

While an update is waiting, the Settings icon in the navigation bar carries a red dot. The dot hides while a print or another job holds the printer.

![Updates settings](../../../images/user/settings-updates.png)

---

## Update Channel

Which releases you get:

| Channel | What you get |
|---------|--------------|
| **Stable** | Tested releases only. Recommended |
| **Beta** | Preview builds with new features. May have rough edges |
| **Dev** | Development builds: the newest code, with the most rough edges |

Changing the channel checks the new channel straight away.

**Mainsail and Fluidd list HelixScreen only on the Stable channel**, except where a firmware mod's own `moonraker.conf` holds the entry (an older installer put it there on some Forge-X and Z-Mod printers; the installer warns about it, and you can delete it). On **Beta** or **Dev**, HelixScreen does not appear in their update manager, and you update it from this screen. The same holds on Stable while a beta build is still installed, because the newest stable release would be older than it; HelixScreen appears there again once a stable release is installed. Moonraker's own beta updates would offer the newest release of every HelixScreen line, older versions included, so HelixScreen keeps it out of that.

- Switching to **Beta** or **Dev** switches the `[update_manager helixscreen]` section in `moonraker.conf` off: its lines stay in the file behind `#~ `, so Moonraker ignores them. Switching back to **Stable** switches it on again. Either way Moonraker then restarts. While a print is running or paused, HelixScreen changes nothing and waits for the print to end. If Moonraker is busy updating something, the change takes effect the next time Moonraker restarts.
- The section always names the `stable` channel. Editing it to `beta` by hand does not change HelixScreen's channel, and HelixScreen sets it back to `stable`.
- This only happens when HelixScreen runs on the same computer as Moonraker, and only for the section that points at this HelixScreen install. The section may sit in a file that `moonraker.conf` includes. On a printer with a firmware mod (Forge-X, Z-Mod), HelixScreen edits only the mod's `user.moonraker.conf`.
- A commented-out copy you edited by hand is left alone; delete it or restore it and re-run the installer if HelixScreen goes missing from Mainsail and Fluidd.
- HelixScreen never adds the section itself. If the installer did not add one, because your printer's Moonraker could not update HelixScreen safely, none appears on Stable either.

> **Note:** Dev builds are meant for people working on HelixScreen and testers who want the newest code. Most people should stay on **Stable** or **Beta**.

---

## Check for Updates

Looks for a newer release on your channel. Until you check, the row shows the version you have. After a check, it shows the result, such as the version that's available.

HelixScreen also checks by itself, about 15 seconds after it starts and then once a day. When that finds a newer release, a **New Version Available** window appears with **View Changelog** to read the release notes, **Install** to start the update at once, and **Ignore** to stop being offered that version. Closing the window any other way means "remind me later". The window never appears while a print is running or being prepared, and it is never raised for an older version.

If the newest release on your channel has no build for your printer, the row says so instead of offering an install, for example "v1.0.5 has no build for the FlashForge Creator 5 Pro, so it can't be installed here. Pick a channel with a newer release."

If your printer can't reach the release server but can reach GitHub, HelixScreen finds the update on GitHub instead and checks it against the same signature, so it installs as usual. A few older releases were published without that signature on GitHub; for one of those the row reads "Couldn't reach the release server, so v1.2.0 can't be verified or installed here." and no install is offered. Check that the printer can open `https://releases.helixscreen.org`; some networks and regions block or throttle it.

A download that fails partway from the release server is tried again from GitHub, and it has to pass the same checks before it installs. Current Dev builds, newer than 1.2.0-alpha.5, also check GitHub on the **Dev** channel: when the release server can't be reached, HelixScreen offers GitHub's newest prerelease instead, and installs it only if it passes the same signature check. 1.2.0-alpha.5 and earlier Dev builds look only at the release server.


If there's a new version, a dialog walks you through installing it:

1. **Update Available**: shows the new version. Tap **Install** to start, or **Cancel**.
2. **Downloading...**: a progress bar shows the download. You can still **Cancel** here, and the download stops within a second or so. A download that receives nothing for 60 seconds fails with **Update Failed**, and **Retry** tries again. If you start another update in the moment before a cancelled download has let go, **Update Failed** says "Previous download still finishing"; wait a few seconds and tap **Retry**.
3. **Verifying...**: HelixScreen checks the download before installing it.
4. **Installing...**: the new version is put in place. **Don't turn off the printer now.**
5. **Update installed!**: the new version is in place.
6. **Hang on, we'll be right back!**: HelixScreen restarts into the new version.

Steps 5 and 6 only flash up for a moment. The install is already done by then; the pause just lets you see it worked.

If something goes wrong, **Update Failed** offers **Retry** to try again or **Close** to give up for now.

> **Caution:** Once installing starts, leave the printer on until HelixScreen restarts by itself. Cutting power during an install can leave HelixScreen broken.

On Android, installing starts Google Play's own update (or opens the Play Store listing) if you installed from Google Play. Otherwise it opens the GitHub release page, where you download the new APK and install it over the old one.

---

## Install Update

> Only shown when a check has found a version to install.

Opens the update dialog above at the **Update Available** step, so you can install a version you found earlier.

If you switched to a channel whose latest release is older than the version you have (going from Beta back to Stable, for example), HelixScreen first asks **Install Older Version?**. Anything added since that older version will be gone.

---

## Automatic Updates

What HelixScreen does when it finds a new version by itself:

| Option | What happens |
|--------|--------------|
| **Off** | Nothing. Check and install from this screen when you want to |
| **Download and ask** | The **New Version Available** window tells you, and you choose when to install. The default |
| **Install overnight** | HelixScreen installs the new version by itself during the night |

**Install overnight** installs only between 03:00 and 04:00 local time (set the time zone in [Language & Time](language-time.md)), and only when:

- nobody has touched the screen for 30 minutes,
- no print is running, paused or starting, and no interrupted print is waiting to be resumed,
- Klipper is ready.

If a print holds the printer, the install waits for the next night. The screen restarts once the new version is in place.

If the new version doesn't start properly (it won't launch, hangs, or keeps crashing), HelixScreen puts the version you had back by itself, within about ten minutes. The next time it starts you'll see **Update Rolled Back**, and it won't install that version by itself again. Your settings are kept.

**Install overnight** is listed only on printers where HelixScreen can roll an update back: Raspberry Pi and other systemd installs, the Creality K1 series, the AD5M on Klipper Mod, the Elegoo Centauri Carbon, and the Snapmaker U1 when HelixScreen was installed with our installer. It isn't offered on the FlashForge AD5X or the Creator 5 line, where Forge-X or Z-Mod looks after the install. On those and other printers the choices are **Off** and **Download and ask**.

---

## When updates come from somewhere else

Some installs can't update themselves. The page tells you so instead of showing buttons that wouldn't work.

- **Software Updates: Managed by your firmware.** Your printer's firmware includes HelixScreen and updates it along with everything else. A Snapmaker U1 running the HelixScreen that PAXX Extended Firmware installs as a firmware component works this way (a stock-firmware U1 updates from the screen like any other printer), and so does any install whose launcher sets `HELIX_DISABLE_AUTO_UPDATES=1`. Nothing checks for updates by itself in this case. The channel, check and install rows are hidden. Update the printer's firmware to get a newer HelixScreen.
- **Software Updates: Not available here. Update from a terminal.** HelixScreen can see new versions but can't write to its own install folder. Tap the row for a QR code that links to instructions: you run the HelixScreen installer with `--update` from a terminal on the printer. [Upgrading](../../UPGRADING.md) lists the other ways to update.

---

[Back to Settings](../settings.md) | [Prev: System](system.md) | [Next: Help & About](help-about.md)
