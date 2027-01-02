# Installing HelixScreen on Android

HelixScreen runs on Android phones, tablets and TVs. It is a [remote screen](../INSTALL.md#remote-screen-setup-run-on-a-separate-device): it talks to your printer's Moonraker over the network and installs nothing on the printer.

## What You Need

- Android 7.0 or newer
- The phone or tablet on the same network as your printer
- Your printer's IP address

## Installing

There are two ways to get it:

- **[Google Play](https://play.google.com/store/apps/details?id=org.helixscreen.app)** installs and updates it like any other app. Play only offers stable releases.
- **An APK from GitHub** works on devices without Play, such as Fire tablets, and is how you run a [beta](beta-features.md#android).

The two are signed differently, so moving from one to the other means uninstalling first and setting the app up again.

### Which APK to download

Get it from the [latest release](https://github.com/prestonbrown/helixscreen/releases/latest):

| File | Use it for |
|------|-----------|
| `helixscreen-android-arm64-v<VERSION>.apk` | Nearly every modern phone and tablet. **Start here** |
| `helixscreen-android-armv7-v<VERSION>.apk` | 32-bit devices, where the arm64 file fails with `INSTALL_FAILED_NO_MATCHING_ABIS`: Fire tablets, older phones, an Echo Show 5 (2nd gen) running LineageOS |
| `helixscreen-android-x86_64-v<VERSION>.apk` | Emulators and x86 Chromebooks |
| `helixscreen-android-universal-v<VERSION>.apk` | Works on everything, but is a larger download. Use it if the arm64 file will not install |

Ignore the `.aab` file on the release page. It is for publishing to Google Play and does not install on a device.

### Installing the APK

1. Download the APK on the device, or copy it there.
2. Open it. Android warns that it came from outside the Play Store and offers to let your browser or file manager install apps. Allow it for that app, then confirm the install.
3. With a cable, `adb install helixscreen-android-arm64-v<VERSION>.apk` from a computer works too.

## First Run

The setup wizard skips the network step. At its [Connection step](getting-started.md#connection), enter your printer's IP address (for example `192.168.1.50`) and leave the port at `7125`.

## Good to Know

- **It turns with the device.** **Settings > Display > Screen Orientation** keeps it in landscape or portrait instead.
- **It asks for very little:** network access, permission to keep the screen awake while you watch a print, and permission to start when the device boots, which it only uses in kiosk mode (below). No location, storage, contacts or camera.
- **On Android TV,** HelixScreen appears in the TV's app row. Arrows on the remote or a D-pad move between controls, and Back goes back one step.
- **If connecting says "Local network access is off",** Android is blocking HelixScreen from your network. Allow HelixScreen's **Nearby devices** permission in Android's app settings.
- **Foldables and unusual screen shapes** can show layout quirks when the device folds or resizes. Reports with a screenshot are welcome.
- **Power controls reach the printer only.** An Android app cannot shut down or restart the device it runs on, so the Shutdown/Reboot widget and the power rows of the Advanced screen act on the printer alone, with no Screen or Both choice. Moonraker power devices, such as smart plugs, work too.

## Updating

**Settings > Updates** tells you when a new version is out. On a copy from Google Play, installing it starts Play's own update. On an APK, it opens the release page, where you download the new APK and install it over the old one.

Your settings survive updates, and an update never overwrites a theme you made or edited. When Android's backup is on, your HelixScreen settings are backed up with the rest of the device and come back on a new device restored from it.

## Removing HelixScreen

Uninstall it like any Android app. If you turned on kiosk mode, turn it off first (see below). Nothing is installed on the printer.

## If Something Goes Wrong

- **It can't find or reach the printer:** check that both are on the same network, and the **Nearby devices** note under [Good to Know](#good-to-know).
- **Anything else:** see [Troubleshooting](../TROUBLESHOOTING.md) or send a [debug bundle](settings/help-about.md#upload-debug-bundle).

## Kiosk mode: a tablet that boots into HelixScreen

A spare tablet can be a dedicated printer screen that starts HelixScreen on its own after every power cut. Kiosk mode is off on every install until you turn it on from a computer, so a phone never changes how it starts.

1. On the tablet, turn on USB debugging. On most Android devices that is **Settings > About** and seven taps on **Build number**; on a Fire tablet it is **Settings > Device Options > About Fire Tablet** and seven taps on **Serial Number**, then **Developer Options > Enable ADB**.
2. Connect it to a computer with [adb](https://developer.android.com/tools/releases/platform-tools) installed, accept the "Allow USB debugging?" prompt, and run:

   ```bash
   adb shell am start -n org.helixscreen.app/.KioskSwitchActivity --ez enable true
   ```

3. On most Android versions, press Home and pick **HelixScreen** as the home app, with **Always**. On a Fire tablet there is no choice to make: Fire OS keeps its own home screen, and HelixScreen starts over it when the tablet boots.

Also worth setting from the computer, so the screen stays on while the tablet is plugged in and never locks:

```bash
adb shell settings put global stay_on_while_plugged_in 7
adb shell locksettings set-disabled true
```

**Display Sleep.** When Android itself never turns the screen off, Display Sleep makes the picture black at the lowest backlight Android allows, and a touch wakes it, like the built-in screen on a printer. On an OLED screen, black pixels are off. Any one of these is enough:

- Kiosk mode is on.
- The device is charging and Android's **Stay awake** option is on. That is the `stay_on_while_plugged_in` setting above, and also a switch in Android's **Developer options**, so it needs no computer.
- Android's screen timeout is set to never, on devices that offer it.

Otherwise HelixScreen lets Android's own screen timeout turn the panel off, and the power button wakes it. This also happens if a device that relies on **Stay awake** loses its charger.

To turn kiosk mode off again:

```bash
adb shell am start -n org.helixscreen.app/.KioskSwitchActivity --ez enable false
```

A tablet left on its charger all the time ages its battery faster. A smart plug on a timer, or a charge limiter if the tablet has one, helps.

## See Also

- [Remote screen setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device)
- [Beta releases](beta-features.md#android): running a beta APK
- [Getting Started](getting-started.md): the setup wizard
