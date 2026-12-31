# Beta Releases and Beta Features

This page explains what a HelixScreen beta is, how to try one, and how to go back to the stable release. It also covers the hidden beta features switch and the K-Touch firmware, which is still a beta port.

---

## What a Beta Is

HelixScreen comes in three kinds of release:

| Release | What it is | Who it is for |
|---------|------------|---------------|
| **Stable** (for example 1.1.4) | A finished release. | Everyone. The default. |
| **Beta** (for example 1.2.0-beta.1) | The next release, ready for daily use, before it is finished. It may have some rough edges. A beta has had more testing than an alpha. | People who want the new features now and can report what they find. |
| **Alpha, the Dev channel** (for example 1.2.0-alpha.12) | The newest code, built while features are still going in. Things can be missing, change from one build to the next, or break. | People working on HelixScreen and testers who want the very latest. |

A beta is meant to run your printer day to day. What can go wrong is usually small: a screen that looks off, a setting with the wrong label, a feature that is not quite finished. If something does go wrong mid-print, the printer itself (Klipper) keeps running the print; HelixScreen is the screen in front of it.

**Use a beta if** you want the next release's features early and are happy to report problems. **Stay on Stable if** the printer does paid work, prints unattended for days, or is a printer you can't easily get to.

When you find a problem, send a debug bundle from **Settings > Help & About > Upload Debug Bundle** and post the share code in the [HelixScreen Discord](https://discord.gg/RZCT2StKhr) or a [GitHub issue](https://github.com/prestonbrown/helixscreen/issues). See [Help & About](settings/help-about.md).

---

## Trying the Beta

### On the screen

1. Open **Settings > Updates**.
2. Set **Update Channel** to **Beta**.
3. HelixScreen checks the Beta channel straight away. Tap **Install Update** when the beta appears.

From then on, HelixScreen offers each new beta, and the stable release when it comes out, since that is newer than the betas before it.

While you are on Beta, Mainsail and Fluidd stop listing HelixScreen in their update manager, and you update from the screen instead. They list it again once you are back on Stable with a stable release installed. [Updates](settings/updates.md#update-channel) explains why.

### From a terminal

Install or update from the Beta channel with `R2_CHANNEL=beta` in front of `sh`:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | R2_CHANNEL=beta sh
```

Or name the beta you want:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --version v1.2.0-beta.8
```

A new install from a beta package starts on the Beta channel. An existing install keeps the channel you picked on the screen. Printers without `curl` use the installer in their install folder, as in [Update from a Terminal](../UPGRADING.md#update-from-a-terminal).

### Android

The beta is not on Google Play. Google Play only ever offers the stable release, so a copy installed from Play stays on stable whatever channel you pick.

To run the beta, download the APK from the beta's page on the [GitHub releases list](https://github.com/prestonbrown/helixscreen/releases) (it is marked **Pre-release**) and install it as described in [Android App](install-android.md). If HelixScreen came from Google Play, uninstall it first: Android refuses to install an APK over an app signed by someone else, and Play and GitHub copies are signed differently. Uninstalling removes your HelixScreen settings, unless Android's backup brings them back.

### iPhone and iPad

The iPhone and iPad app gets betas through Apple's TestFlight. There is no channel to pick in the app. See [iPhone and iPad App](install-ios.md).

### BigTreeTech K-Touch

The [browser flasher](https://helixscreen.org/flash/) offers the current beta beside the stable release. Pick **Beta** and leave **Erase the panel first** unticked to keep the panel's WiFi and settings; going back to stable works the same way. A panel that already runs a beta gets the newest beta selected for it.

---

## Going Back to Stable

1. Open **Settings > Updates** and set **Update Channel** to **Stable**.
2. HelixScreen checks the Stable channel. The newest stable release is older than your beta, so **Install Update** asks **Install Older Version?** first.
3. Tap to confirm. HelixScreen installs the stable release and restarts.

From a terminal, name the stable version you want, for example:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --version v1.1.7
```

`--update` alone never installs an older version, so it stops and says HelixScreen is already newer. See [Upgrade to a Specific Version](../UPGRADING.md#upgrade-to-a-specific-version) for the safest way to install an older release.

What going back costs you:

- **Anything added in the beta is gone,** along with its settings.
- **Settings the beta converted are not converted back.** The stable release reads the settings it knows and leaves the rest of the file alone.
- **Widgets the stable release does not know** drop off the home screen. Installing the beta again brings them back.
- **Going from 1.2 back to 1.1: Hardware Health starts with an empty list.** 1.2 keeps its list of your printer's hardware in a new form that 1.1 does not read.

On Android, install the stable APK from the [latest release](https://github.com/prestonbrown/helixscreen/releases/latest); Android may ask you to uninstall the beta first. To move back to Google Play, uninstall the APK and install from Play.

---

## Update Channels

**Settings > Updates > Update Channel** offers three channels on every install that can update itself:

| Channel | What you get |
|---------|--------------|
| **Stable** | Stable releases only. The default |
| **Beta** | Betas, and each stable release as it comes out |
| **Dev** | Alphas, and each beta as it comes out |

The channel is also kept in `settings.json` as `update.channel` (0 = Stable, 1 = Beta, 2 = Dev).

The iPhone and iPad app has no channel row: the App Store and TestFlight decide which version it gets. Installs whose firmware manages HelixScreen show **Managed by your firmware** instead of the channel row.

---

## The Beta Features Switch

HelixScreen also has a hidden switch for features that are not ready to show everyone. It is separate from the Beta channel: a stable release can have it on, and a beta can have it off.

To turn it on or off, tap **Current Version** seven times in **Settings > Help & About > About**. Each tap has to come within two seconds of the one before, the screen counts down the last three, and a message reads **Beta features: ON** or **Beta features: OFF**. You can also set `"beta_features": true` in `settings.json`.

No feature needs the switch right now. Everything it once held is available to everyone: the Dev update channel, the sound system, the calibration tools (PID, MPC, input shaper, Z offset, probe management, belt balance, pressure advance and tool offsets), the spool wizard, the G-code console, timelapse, the macro browser, pausing at a layer, choosing lanes to dry, the HelixPrint plugin prompt and multi-printer management.

---

## ESP32-S3 Firmware (Beta)

Besides running on a printer's host computer (Linux, Raspberry Pi, Android, iPhone and iPad), HelixScreen can be built as firmware that runs directly on ESP32-S3 display panels, the BTT K-Touch class of hardware.

**Status: beta.** This is the newest port, so expect rough edges and missing features. The other platforms are unaffected.

What works today:

- Boots to the Home panel; heavier screens load on first visit to fit the panel's memory
- Live printer status and bed mesh over WiFi through Moonraker
- WiFi setup on first boot: the panel broadcasts its own setup hotspot. Join it from your phone to set up the network
- Updating over USB that keeps your WiFi and settings. There are no over-the-air updates yet
- Languages: English, English (UK), German, French, Spanish, Russian, Portuguese, Italian, Polish, Turkish, Dutch, Swedish and Ukrainian (reads in English until its translation arrives). Chinese, Japanese and Korean are left out: the firmware carries no font for them
- Printer pictures for the DIY and Klipper-converted machines an add-on panel usually drives (Voron, RatRig, Sovol SV08, Zero G and others); other printers show a generic picture
- Notification history: tap the bell to see past alerts
- Temperature graphs that start from the printer's recent history

Not yet available on this target: the camera feed and QR features, the 2D G-code view, and the 3D bed mesh view.

Each release since the 1.1 betas includes a ready-to-flash firmware zip. Installing, first-boot setup, updating and recovery are covered in [K-Touch Install](install-esp32.md).

---

**Next:** [Tips & Best Practices](tips.md) | **Prev:** [Advanced Features](advanced.md) | [Back to User Guide](../USER_GUIDE.md)
