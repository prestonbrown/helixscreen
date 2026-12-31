<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# HelixScreen Privacy Policy

**Effective date**: July 2026
**Last updated**: December 2026

---

## 1. Data Controller

356C LLC ("we", "us", "our") is the data controller for information collected through the HelixScreen telemetry system.

**Contact**: privacy@helixscreen.org

---

## 2. Overview

HelixScreen is open-source touchscreen software for Klipper 3D printers. It includes an optional telemetry system that collects anonymous usage data to help us improve the software. This privacy policy explains what data is collected, how it is processed, and what rights you have.

The key points:

- Telemetry is **opt-in only** (disabled by default). The one exception: when you choose to send a crash report, one crash event goes with it (Section 3)
- Telemetry is **anonymous**: it is sent under a random device ID, never your name, account or address
- You can **see** what is waiting to be sent, **turn sharing off**, and **delete what this device has sent** at any time, from the device itself
- Raw telemetry is deleted after **365 days**

---

## 3. Legal Basis for Processing

We process telemetry data under **consent** (GDPR Article 6(1)(a)). Telemetry is disabled by default and only activated when you explicitly enable it via the Settings panel. You may withdraw consent at any time by disabling the telemetry toggle.

Sending a crash report is a separate act of consent. When you tap to send one, HelixScreen also sends a single crash event (Section 4.3), even with telemetry off. No other telemetry event goes with it.

Telemetry is anonymous: it holds a random device ID and nothing that ties it to you (Section 6). You can still delete what your device has sent, yourself (Section 9.3).

---

## 4. Data Collected

When telemetry is enabled, HelixScreen collects the categories of events described below. The three most detailed categories (Session, Print Outcome, Crash) have full field tables here; the remaining diagnostic and usage events are summarized in Section 4.4, with complete field-by-field detail in the user-facing [Telemetry documentation](TELEMETRY.md).

### 4.1 Session Events

Recorded once per application launch. Fields your system or printer does not report are left out.

| Field | Type | Description |
|-------|------|-------------|
| `schema_version` | integer | Event schema version (currently `3`) |
| `event` | string | Always `"session"` |
| `device_id` | string | Anonymous device ID, hashed twice (Section 6) (64-char hex) |
| `timestamp` | string | ISO 8601 UTC timestamp (e.g., `"2026-02-08T14:30:00Z"`) |
| `app_version` | string | HelixScreen version that sent the event |
| `app_platform` | string | Hardware platform (e.g., `"pi"`, `"mips"`) |
| `app_board` | string | Printer board, where HelixScreen can tell (e.g., `"ad5x"`) |
| `boot_id` | string | Random ID generated at each start and never saved, so reports from one run can be told apart from other runs |
| `app.version` | string | HelixScreen software version (e.g., `"1.2.0"`) |
| `app.platform` | string | Hardware platform (e.g., `"pi"`, `"mips"`) |
| `app.display` | string | Display resolution (e.g., `"800x480"`) |
| `app.display_backend`, `app.input_type` | string | How the screen is drawn, and whether input is touch or a mouse |
| `app.has_backlight`, `app.has_hw_blank` | boolean | Whether HelixScreen can control the backlight, and blank the panel in hardware |
| `app.theme` | string | `"dark"` or `"light"` |
| `app.locale` | string | Language setting (e.g., `"en"`) |
| `app.zip_tool` | string | Which tool the system has for unpacking updates (`"unzip"`, `"python"`, `"none"`) |
| `app.install_source` | string | Channel that installed HelixScreen, one word from a fixed list (e.g., `"kiauh"`, `"curl"`, `"unknown"`) |
| `app.host_mod` | string | Firmware mod on the printer, one word from a fixed list (e.g., `"forge_x"`, `"none"`) |
| `app.gcode_render_mode` | string | G-code preview setting, one word from a fixed list (`"auto"`, `"3d"`, `"2d"`, `"thumbnail"`) |
| `app.gpu_3d_blocked` | boolean | Whether the 3D preview is turned off after a graphics driver crash |
| `app.gl_renderer` | string | Graphics renderer name with driver and version detail removed (e.g., `"V3D 4.2"`), once a 3D preview has been shown; HelixScreen stores the last value on the device and sends it again on later launches until a new preview replaces it |
| `app.gl_software` | boolean | Whether that renderer draws on the CPU rather than a GPU |
| `app.gl_identity_prior_run` | boolean | `true` when the graphics fields were stored by the previous launch rather than measured in this one |
| `app.gl_driver` | string | Graphics driver name from the renderer string (e.g., `"Panfrost"`) |
| `app.gl_version` | string | Graphics API and driver version (e.g., `"OpenGL ES 3.1 Mesa 22.3.6"`) |
| `app.gpu_denylisted` | boolean | Whether the 3D preview was refused on this GPU, because its driver is known to crash with the draws it would make |
| `host.board_model` | string | Board model from the device tree, set by the board's maker (e.g., `"Xunlong Orange Pi 4 LTS"`); never a serial number |
| `host.soc` | string | Chip named by the device tree (e.g., `"rockchip,rk3399"`) |
| `host.gpu_driver` | string | Kernel driver behind the graphics render device (e.g., `"panfrost"`) |
| `host.arch`, `host.cpu_model` | string | Processor type and model |
| `host.cpu_cores`, `host.ram_total_mb` | integer | Number of processor cores and memory size |
| `host.os` | string | Operating system name reported by your printer's Moonraker (e.g., `"Debian GNU/Linux 12"`) |
| `host.screen_locality` | string | Whether the screen runs on the printer (`"local"`) or drives it over the network (`"remote"`) |
| `printer.detected_model` | string | The saved printer model, as described in Section 4.5 |
| `printer.kinematics`, `printer.build_volume` | string | Motion system and printable size in millimeters |
| `printer.mcu`, `printer.mcu_count`, `printer.extruder_count` | string, integer | Main control board chip, number of control boards and of extruders |
| `printer.has_heated_bed`, `printer.has_chamber` | boolean | Heated bed and chamber support |
| `printer.klipper_version`, `printer.moonraker_version` | string | Software versions on the printer |
| `features` | array of strings | What the printer has, from a fixed list (e.g., `"bed_mesh"`, `"probe"`, `"spoolman"`) |

### 4.2 Print Outcome Events

Recorded when a print job reaches a terminal state (completion, failure, or cancellation).

| Field | Type | Description |
|-------|------|-------------|
| `schema_version` | integer | Event schema version (currently `3`) |
| `event` | string | Always `"print_outcome"` |
| `device_id` | string | Anonymous device ID, hashed twice (Section 6) |
| `timestamp` | string | ISO 8601 UTC timestamp |
| `app_version` | string | HelixScreen version that sent the event |
| `app_platform` | string | Hardware platform (e.g., `"pi"`, `"mips"`) |
| `app_board` | string | Printer board, where HelixScreen can tell (e.g., `"ad5x"`) |
| `boot_id` | string | Random ID generated at each start and never saved, so reports from one run can be told apart from other runs |
| `outcome` | string | `"success"`, `"failure"`, or `"cancelled"` |
| `duration_sec` | integer | Print duration in seconds |
| `phases_completed` | integer | The furthest print start phase reached, as a number (13 means the print start finished) |
| `filament_used_mm` | float | Filament consumed in millimeters |
| `filament_type` | string | Filament material type (e.g., `"PLA"`, `"PETG"`, `"ABS"`); when the file names none, the loaded material's name from HelixScreen's built-in filament database, never a material type you defined or any text you typed |
| `nozzle_temp` | integer | Highest nozzle target during the print, in degrees Celsius |
| `bed_temp` | integer | Highest bed target during the print, in degrees Celsius |
| `progress_pct` | integer | How far the print got, 0 to 100 |
| `cancel_origin` | string | For a canceled print, `"in_app"` or `"external"` |
| `failure_class` | string | For a failed or canceled print, one value from a fixed list of reasons (see the [Telemetry documentation](TELEMETRY.md)); Klipper's message text is never sent |
| `cancelled_first_layer` | boolean | For a canceled print, whether it stopped on its first layer; left out when the layer is unknown |
| `days_since_coach`, `days_since_pa_tower`, `days_since_calibration` | integer | Whole days since you last ran the First-Layer Coach, a pressure advance tower or guided calibration, up to 31 (31 also means never) |

### 4.3 Crash Reports

Written to local storage at crash time using async-signal-safe functions. Picked up and enqueued on the next application startup.

| Field | Type | Description |
|-------|------|-------------|
| `schema_version` | integer | Event schema version (currently `3`) |
| `event` | string | Always `"crash"` |
| `device_id` | string | Anonymous device ID, hashed twice (Section 6) |
| `timestamp` | string | ISO 8601 UTC timestamp |
| `app_version` | string | HelixScreen version at time of crash |
| `app_platform` | string | Hardware platform (e.g., `"pi"`, `"mips"`) |
| `app_board` | string | Printer board, where HelixScreen can tell (e.g., `"ad5x"`) |
| `boot_id` | string | Random ID generated at each start and never saved, so reports from one run can be told apart from other runs |
| `signal` | integer | POSIX signal number (e.g., `11` for SIGSEGV) |
| `signal_name` | string | Signal name (e.g., `"SIGSEGV"`, `"SIGABRT"`, `"SIGBUS"`, `"SIGFPE"`) |
| `uptime_sec` | integer | Application uptime in seconds at time of crash |
| `recorded_by` | string | `"watchdog"` when HelixScreen's supervisor recorded the crash because the app could not; absent otherwise |
| `backtrace` | array of strings | Stack frame addresses in hexadecimal |
| `fault_addr` | string | The memory address the crash was caused by, in hexadecimal |
| `fault_code` | integer | The operating system's code for the kind of fault (e.g., `1` for an address with nothing mapped) |
| `fault_code_name` | string | That code's name (e.g., `"SEGV_MAPERR"`) |
| `reg_pc`, `reg_sp`, `reg_lr`, `reg_bp` | string | The program counter, stack pointer, return address and frame pointer at the crash, as hexadecimal addresses |
| `load_base` | string | The address HelixScreen's program was loaded at, so the other addresses can be matched to its code |
| `crash_frame` | string | The first stack frame inside HelixScreen's program, as a hexadecimal distance from `load_base`: a position in the program file, never a memory address or a path. Empty when no frame is inside the program |
| `memory_map` | array of strings | The program files mapped into HelixScreen's own process (HelixScreen and the system libraries it uses), with their address ranges. Each path is cut to the file name (e.g., `helix-screen`, `libc.so.6`) before sending, so no folder or account name leaves your device |
| `extra_registers` | object | The values of the processor registers that hold a function's saved state (for example `x19` to `x28` on 64-bit ARM), as hexadecimal numbers. Registers that pass data between functions are never sent, since at a crash they can hold part of a filename or other text |

### 4.4 Diagnostic and Usage Events

In addition to the three categories above, HelixScreen records the following diagnostic and usage events. Each contains only the data described; none contains filenames, G-code content, credentials, or free text you have entered. One field, the update events' `install_detail`, carries text written by the installer rather than a fixed value. Full field tables are in the [Telemetry documentation](TELEMETRY.md).

| Event | When recorded | What it contains |
|-------|---------------|------------------|
| Update events | When the in-app updater runs | Whether an update attempt succeeded or failed, and version/platform context. For a failure: a fixed reason name, the server's answer, the download size and server, the installer's exit code, and up to 120 characters of the installer's own message (`install_detail`) with identifiers such as hostnames removed |
| Memory snapshots | Hourly and at startup | Resident/virtual memory usage and uptime, plus print, connection, Klipper and display-sleep state as small numbers and how many files and threads the app has open (for leak detection) |
| Memory warnings | When memory pressure is detected | The same memory-usage figures at the moment of a warning; at the warning and critical levels, the names and memory use of the three largest programs, each a name from a fixed list of known programs and printer services, or "other" for any program not on it (never arguments, paths, or a program's own name when it is not on the list) |
| Hardware profile | Once per session | Saved printer model, kinematics, MCU, extruder/fan counts, capability flags, and Klipper configuration identifiers (see Section 4.5) |
| Settings snapshot | Once per session | Your preferences: theme and its name, brightness, language, animations, sound, 12 or 24 hour clock, update channel, screensaver, dim and sleep times, HelixScreen's internal names of the widgets on your Home screen, and whether you use Spoolman or more than one printer |
| Settings changes | Batched over 30 seconds after a change | The name of a changed setting and its old/new value — enumerated category values only, never free text |
| Panel usage | Every 4 hours and at close | Time spent on each screen, how often each dialog opened, visit counts, how many times each pop-up screen or dialog was closed within 3 seconds of opening, for each warning on a fixed list how often it appeared and whether you acted on it, declined it or dismissed it, for the camera view the camera software type, how often a stream started or failed and its frame rate range (no images, addresses or camera names), the number of taps, taps on buttons that were grayed out at the time (by HelixScreen's internal button name), taps that landed on nothing tappable (with the screen size class, the display scale setting and how far the nearest button was, in four ranges; no touch positions), idle-screen time, and counts of feature use from a fixed list (never file, macro or object names, or anything typed), for each listed feature how many whole days after you started sharing usage data you first used it (sent once), with the saved printer model |
| Screensaver usage | Every 4 hours and at close, if a screensaver ran | How long each screensaver ran, how often it started, what ended it, and whether it was too heavy for the printer |
| Performance snapshots | Hourly and at close | Frame-render timing percentiles and dropped-frame counts, and the graphics renderer name once known (no user content) |
| Connection stability | Every 4 hours and at close | Connect/disconnect counts and total connected time |
| Print start context | When a print begins | Print source, whether the file has a thumbnail, a bucketed file-size range, the slicer's name, its time estimate as a range, the number of tools, and whether a filament system is connected. Never the filename |
| Filament operations | When a multi-material system finishes a load, unload or tool change; successes and repeated failures are sent as counts | The kind of system, the operation, whether it succeeded, failed or was canceled, a failure reason from a fixed list, a duration range, whether a print was running and how many such operations the event counts; never lane names, spool details or the system's messages |
| Setup wizard runs | When the setup wizard finishes, and only if you turned telemetry on | Which setup step you reached, whether setup finished, and how long it took. Recorded on your device during setup and sent only if you turn telemetry on; deleted if you do not |
| Calibration outcomes | When a step of the guided calibration run ends | Which calibration it was, whether it completed, was stopped or failed, a failure reason from a fixed list and a duration range; never the measured results |
| Error events | When a non-fatal error occurs (rate-limited) | An error category, code, and the operation being attempted; for a frozen screen, also which screen was open, the graphics renderer name, free memory and HelixScreen's count of memory reads from storage |
| Skipped background work | Every 4 hours, if any was skipped, and at close | How many pieces of work were dropped because their screen had closed, by HelixScreen's internal names |

### 4.5 Klipper Configuration Identifiers

The Hardware Profile event (Section 4.4) includes **firmware-defined object names** from your Klipper configuration, so we can accurately detect printer models and understand which hardware and features are in use. Specifically, it may include:

- The saved printer model, chosen by you or detected (e.g., `"Voron 2.4"`); a model you added yourself is sent only as `user_defined`
- How detection reads the printer now: the model and alternatives it names, its score, who set the saved model, your answer to a printer type warning, which of HelixScreen's own hostname patterns matched (never the hostname), and axis limits and bed size
- G-code macro names (e.g., `"PRINT_START"`, `"CLEAN_NOZZLE"`) — up to 200
- Stepper motor names (e.g., `"stepper_x"`)
- Temperature sensor and filament sensor names
- LED / neopixel names
- The list of active Klipper objects (e.g., `"toolhead"`, `"bed_mesh"`)

These are **configuration identifiers defined by your printer's firmware and config files**, not personal data. We do **not** collect the *contents* of your configuration (parameter values, macro bodies, or G-code), and these identifiers are not serial numbers, hostnames, or network identifiers. They are transmitted alongside the anonymized `device_id` and cannot be linked back to you (see Section 6).

### 4.6 Crash Reports and Debug Bundles You Send

These are not telemetry. HelixScreen sends them only when you ask it to, to `crash.helixscreen.org`, and they hold more than telemetry does.

- **A crash report** holds the crash details in Section 4.3 and recent log output. It is filed as an issue on HelixScreen's public GitHub page, after identifying details we recognize are removed.
- **A debug bundle** holds HelixScreen's log and settings, your Klipper `printer.cfg` and the files it includes, macro names, system details, crash history and any note you typed. It includes the Klipper and Moonraker logs only if you switch that on. It is stored privately under a share code, and we get an email with the share code, printer model, version and your note.

Before a debug bundle leaves your device, HelixScreen removes passwords, API keys and tokens, Wi-Fi network names, email addresses and MAC addresses. It can only remove what it recognizes, and file paths stay as they are.

A debug bundle also carries the `device_id` from Section 6, so support can match it to that device's telemetry. If you give us a share code along with your name or account, we can link that telemetry to you.

We delete debug bundles 180 days after we receive them, or sooner if you delete your data (Section 9.3).

---

## 5. Data NOT Collected

HelixScreen's telemetry **does not** collect, process, or store any of the following (debug bundles are covered in Section 4.6):

- File names, file paths, or directory structures
- G-code content, sliced files, or print job metadata beyond what is listed above
- IP addresses (local or public). Like any website, our server sees the address a request comes from; it uses it only to limit how many requests one address can make, and does not store it with your events
- MAC addresses or other hardware network identifiers
- Hostnames, printer names, or Klipper instance names
- Usernames, passwords, or authentication credentials
- Moonraker API keys or tokens
- Camera images, video, or webcam streams
- WiFi SSIDs, network topology, or connection details
- Device serial numbers (printer, control board, display)
- The **contents** of your Klipper configuration — parameter values, macro bodies, or G-code (only firmware-defined object *names* are collected, as disclosed in Section 4.5)
- Email addresses or other contact information
- Location data or timezone information
- Browsing history or usage patterns outside of HelixScreen

---

## 6. How Telemetry Stays Anonymous

Each HelixScreen installation generates two random values on first launch:

1. A **UUID v4** (128-bit random identifier)
2. A **salt** (also a UUID v4, used as a cryptographic salt)

Both values are stored on the device and are **never sent with telemetry**. They are used off the device only when you delete your data (Section 9.3): HelixScreen then sends the salt and a hash of the UUID, which prove the data is yours, and replaces both values with new ones.

The device identifier included in telemetry events is computed as:

```
device_id = SHA-256( SHA-256(uuid) + salt )
```

This means:

- **Irreversibility**: SHA-256 is a one-way cryptographic hash function. The original UUID cannot be recovered from the `device_id`.
- **Salt uniqueness**: Each device uses a unique, randomly generated salt. Even identical UUIDs (astronomically unlikely) would produce different `device_id` values.
- **No cross-referencing**: Without access to the device's local files, or a debug bundle you sent (Section 4.6), there is no way to link a `device_id` to a physical device, user, or network.

The device ID is random. It lets us see that two reports came from the same device, but not whose device it is.

---

## 7. Data Storage and Security

### 7.1 Local Storage

Before transmission, events are stored in a JSON file (`telemetry_queue.json`) in the HelixScreen configuration directory on the device. A second file, `telemetry_usage_history.json`, keeps the dates the usage reports are measured from: the day the device first shared usage data, the day each listed feature was first used, and the last day of each listed calibration run. It holds dates only, never times or content, apart from the setup wizard run in progress: the steps reached and when the run started. That record is kept during setup even with telemetry off, so it can be sent if you turn telemetry on at the end, and is deleted if you do not. Both files are protected by the device's filesystem permissions.

### 7.2 Transmission

Events are transmitted via **HTTPS** (TLS-encrypted) POST requests to:

```
https://telemetry.helixscreen.org/v1/events
```

Events are sent in batches of up to 20, with a minimum interval of 24 hours between transmission attempts. After a failed attempt, HelixScreen tries again within hours, waiting longer after each failure, up to 7 days.

### 7.3 Server-Side Storage

Received events are stored with encryption at rest. Access to raw event data is restricted to authorized personnel within 356C LLC.

### 7.4 Android Device Backup

On Android, the system backup service can copy HelixScreen's settings to your own Google account, so a new phone can restore them. Those settings include your printer connection details, such as the Moonraker address and any API key you entered. This copy goes to Google under your account's backup settings, never to 356C LLC. The telemetry queue, the device's telemetry ID and crash files are left out of it. You can turn Android backup off in your phone's system settings.

---

## 8. Data Retention

| Data Type | How long we keep it |
|-----------|-----------------|
| Raw telemetry events | 365 days from receipt |
| Dashboard copy of telemetry events | 90 days from receipt |
| Debug bundles | 180 days from receipt |
| Monthly totals and other statistics | Indefinitely (no device IDs) |
| First-seen register: a further one-way hash of each `device_id` with the first and latest day it reported, used only to count new devices | Until the device has not reported for 365 days |
| Daily error count per device, used to limit floods of error reports | 3 days |
| Record of a deletion request: a further one-way hash of the deleted `device_id`, used only to refuse data that arrives late | 365 days |
| Local queue on device | Until sent and acknowledged, or until you clear it |

Statistics are counts, such as how many devices run on each kind of hardware. In the monthly totals, a value reported by fewer than five devices is grouped under "other" or left out.

---

## 9. Your Rights

### 9.1 Right to Withdraw Consent

You may withdraw consent at any time by navigating to **Settings > System > Share Usage Data** and disabling the toggle. When disabled:

- No new events are recorded
- No queued events are transmitted. They stay on your device until you clear them or turn sharing on again, which sends them. Sending a crash report while sharing is off deletes them
- A crash report you choose to send still carries one crash event (Section 3)
- The usage history file (Section 7.1) is deleted
- The preference is persisted and survives application restarts

### 9.2 Right to Erasure of Local Data

You may delete all locally queued telemetry events by navigating to **Settings > System > View Telemetry Data** and tapping **Clear All Events**. This permanently removes all pending events and the usage history file from your device.

### 9.3 Right to Erasure of Data You Have Sent

Go to **Settings > System > View Telemetry Data** and tap **Delete My Data**. You do not need an account, and you do not need to contact us. HelixScreen then:

1. Turns sharing off and clears the telemetry stored on the device
2. Gives the device a new random ID, so anything you share later is not connected to the old data
3. Asks our server to delete what this device sent under the old ID. If the device is offline, it keeps trying until the request gets through

Our server deletes this device's raw telemetry events, its entry in the first-seen register, and its debug bundles. This normally takes a day or two. Telemetry that arrives under the old ID in the next 365 days is refused.

This does not remove:

- **The dashboard copy** of telemetry events, which cannot be deleted one device at a time. It expires 90 days after we received it
- **Crash reports** you chose to send, which are public GitHub issues and stay there
- **Monthly totals and other statistics**, which hold no device ID
- **The email** we get when a debug bundle arrives (Section 4.6)
- **Older backups** of our own computers, which can hold a copy of deleted events until the backup expires, at most about a year later. We do not restore deleted data from them

Only the device itself can prove which data is its own. If its storage was wiped or replaced before you deleted your data, we cannot tell which data was yours. It is deleted when it reaches the ages in Section 8.

### 9.4 Right to Information

You can inspect the exact data queued for transmission at any time via **Settings > System > View Telemetry Data**. The raw JSON shown is identical to what would be sent to the server.

### 9.5 Right to Lodge a Complaint

You have the right to lodge a complaint with a supervisory authority if you believe your data has been processed unlawfully.

---

## 10. Data Transfers

We prefer EU-region storage for telemetry data. If data is processed outside the EU/EEA, appropriate safeguards are in place in accordance with GDPR Chapter V.

---

## 11. Children's Privacy

HelixScreen does not knowingly collect data from children under 16. The telemetry system does not ask for a name, age, account or contact details.

---

## 12. Third-Party Sharing

We do not sell, rent, or share raw telemetry data with third parties. Statistics that contain no device ID may be published in release notes, blog posts, or community discussions (e.g., "85% of HelixScreen users run on Raspberry Pi hardware").

---

## 13. Open Source Transparency

HelixScreen is open-source software. The complete telemetry implementation is available for public review:

- **Telemetry manager**: `src/diagnostics/telemetry_manager*.cpp`
- **Crash handler**: `src/diagnostics/crash_handler.cpp`
- **Unit tests**: `tests/unit/test_telemetry_manager.cpp`
- **User documentation**: `docs/user/TELEMETRY.md`

You are welcome to audit the source code to verify that the telemetry system behaves exactly as described in this policy.

---

## 14. Changes to This Policy

We may update this privacy policy from time to time. Changes will be communicated through:

- Release notes accompanying the HelixScreen version that includes the change
- An updated "Last updated" date at the top of this document

Material changes that expand the scope of data collection or change how the device ID is made will be accompanied by a consent reset, requiring users to re-enable telemetry under the new terms.

---

## 15. Contact

For questions, concerns, or requests regarding this privacy policy or HelixScreen's telemetry system:

**Email**: privacy@helixscreen.org
**Project**: https://github.com/prestonbrown/helixscreen
