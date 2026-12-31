<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Telemetry

HelixScreen includes an optional, anonymous telemetry system that helps us understand how the software is used in the real world. This page explains exactly what is collected, how your privacy is protected, and how to control it.

## TL;DR

- Telemetry is **OFF by default**. You must opt in. The one exception: [sending a crash report](#crash-reports) also sends a crash event.
- Data is **anonymous**. It is sent under a random device ID, never your name, account or address.
- You can **see it, turn it off, and delete what this device has sent** at any time, from the device itself.
- Raw data is deleted after **365 days**.
- No filenames, G-code, IP addresses, or personal information is ever collected.

---

## What Is Collected

When telemetry is enabled, HelixScreen collects the following types of events:

### Fields on every event

Every event starts with the same few fields, so we can tell which release, platform and board it came from:

| Field | Description | Example |
|-------|-------------|---------|
| `schema_version` | Format version of the event | `3` |
| `event` | Event type identifier | `"session"` |
| `device_id` | Anonymous device ID (see below) | `"a3f8c1..."` (64-char hex) |
| `timestamp` | ISO 8601 UTC timestamp | `"2026-02-08T14:30:00Z"` |
| `app_version` | HelixScreen version that sent it | `"1.2.0"` |
| `app_platform` | Hardware platform | `"pi"`, `"mips"` |
| `app_board` | Printer board, where HelixScreen can tell | `"ad5x"` |
| `boot_id` | Random ID for this run of HelixScreen | `"9f2c41d07ab3e855"` |

`boot_id` is 16 random characters generated each time HelixScreen starts. It is never saved on your device, so it cannot be traced across restarts or back to you. It only lets us tell two reports from the same run apart from reports of different runs.

The tables below list each event's own fields; these shared fields are not repeated.

### Session Events

Recorded once per application launch. Helps us understand the hardware landscape.

| Field | Description | Example |
|-------|-------------|---------|
| `app.display` | Display resolution | `"800x480"` |
| `app.locale` | Language setting | `"en"` |
| `app.version`, `app.platform`, `app.board` | The same three values as `app_version`, `app_platform` and `app_board` | `"1.2.0"`, `"pi"` |
| `app.theme` | Light or dark mode | `"dark"` |
| `app.display_backend`, `app.input_type` | How the screen is drawn, and whether input is touch or a mouse | `"DRM/KMS"`, `"touch"` |
| `app.has_backlight`, `app.has_hw_blank` | Whether HelixScreen can control the backlight, and blank the panel in hardware | `true` |
| `app.zip_tool` | Which tool the system has for unpacking updates (`unzip`, `python`, `none`) | `"unzip"` |
| `app.install_source` | Channel that installed HelixScreen, from a fixed list (`helix-installer`, `kiauh`, `helper-script`, `curl`, `other`, `unknown`) | `"kiauh"` |
| `app.host_mod` | Firmware mod running on the printer, from a fixed list (`forge_x`, `zmod`, `klipper_mod`, `cosmos`, `paxx`, `simple_af`, `rinkhals`, `none`) | `"none"` |
| `app.gcode_render_mode` | G-code preview setting, from a fixed list (`auto`, `3d`, `2d`, `thumbnail`) | `"auto"` |
| `app.gpu_3d_blocked` | Whether the 3D preview is turned off after a graphics driver crash | `false` |
| `app.gl_renderer` | Graphics renderer name, with driver and version detail removed; once a 3D preview has been shown, and from then on on every launch (the last known value is kept in the config folder) | `"V3D 4.2"` |
| `app.gl_software` | Whether that renderer draws on the CPU instead of a GPU | `false` |
| `app.gl_identity_prior_run` | Present and `true` when the graphics fields above were stored by the previous launch rather than measured this launch | `true` |
| `app.gl_driver` | The driver name a renderer string carries in parentheses (first part only, 32 characters at most) | `"Panfrost"` |
| `app.gl_version` | Graphics API and driver version (48 characters at most) | `"OpenGL ES 3.1 Mesa 22.3.6"` |
| `app.gpu_denylisted` | Whether HelixScreen refused to draw 3D on this GPU, because its driver is known to crash with the draws it would make | `true` |
| `host.board_model` | Board model the device tree names, set by the board's maker (48 characters at most); absent where the system has none | `"Xunlong Orange Pi 4 LTS"` |
| `host.soc` | The chip the device tree names (32 characters at most) | `"rockchip,rk3399"` |
| `host.gpu_driver` | Kernel driver behind the graphics render device | `"panfrost"` |
| `printer.detected_model` | The saved printer model, chosen by you or detected. A model you added yourself is sent as `user_defined` | `"Voron 2.4"` |
| `host.arch`, `host.cpu_model`, `host.cpu_cores`, `host.ram_total_mb` | Processor type, model, core count and memory size | `"aarch64"`, `4`, `1024` |
| `host.screen_locality` | Whether the screen runs on the printer (`local`) or drives it over the network (`remote`) | `"local"` |
| `host.os` | Operating system name your printer's Moonraker reports | `"Debian GNU/Linux 12"` |
| `printer.kinematics`, `printer.build_volume` | Motion system and printable size in mm | `"corexy"`, `"350x350x340"` |
| `printer.mcu`, `printer.mcu_count`, `printer.extruder_count` | Main control board chip, number of boards and of extruders | `"stm32h723xx"`, `2`, `1` |
| `printer.has_heated_bed`, `printer.has_chamber` | Heated bed and chamber support | `true` |
| `printer.klipper_version`, `printer.moonraker_version` | Software versions on the printer | `"v0.12.0"` |
| `features` | A list of what the printer has, from a fixed set (bed mesh, probe, LEDs, Spoolman, HelixPrint plugin, filament system and so on) | `["bed_mesh", "probe"]` |

### Print Outcome Events

Recorded when a print finishes (success, failure, or cancellation). Helps us track print success rates and understand failure patterns.

| Field | Description | Example |
|-------|-------------|---------|
| `outcome` | Print result | `"success"`, `"failure"`, `"cancelled"` |
| `duration_sec` | Total print duration in seconds | `3600` |
| `phases_completed` | The furthest print start phase reached, as its number in that build (13 = complete) | `13` |
| `filament_used_mm` | Filament consumed in millimeters | `1500.0` |
| `filament_type` | Filament material, from the file; when the file names none, the material of the lane or spool loaded during the print, as HelixScreen's built-in filament database names it (a material type you defined yourself, or one the database does not know, is left empty) | `"PLA"`, `"PETG"`, `"ABS"` |
| `nozzle_temp` | Highest nozzle target during the print, in degrees C | `215` |
| `bed_temp` | Highest bed target during the print, in degrees C | `60` |
| `progress_pct` | How far the print got, 0 to 100 | `37` |
| `cancel_origin` | For a canceled print: whether it was canceled on this screen (`in_app`) or elsewhere, such as Mainsail, Fluidd or a macro (`external`) | `"in_app"` |
| `failure_class` | For a failed or canceled print: why it stopped, as one value from a fixed list (`none`, `thermal_runaway`, `heater`, `mcu_shutdown`, `emergency_stop`, `driver`, `homing_probe`, `move`, `accelerometer`, `config`, `gcode_error`, `runout`, `filament_system`, `timeout`, `klippy_shutdown`, `other`, `unknown`) | `"runout"` |
| `cancelled_first_layer` | For a canceled print: whether it stopped on its first layer. Left out when the slicer reports no layers | `true` |
| `days_since_coach`, `days_since_pa_tower`, `days_since_calibration` | Whole days since you last ran the First-Layer Coach, a pressure advance tower or guided calibration, up to 31. 31 also means never | `4` |

HelixScreen works out `failure_class` on the device from Klipper's message and state. The message itself is never sent.

### Crash Reports

Recorded automatically when HelixScreen crashes. Picked up on the next startup. Helps us catch and fix regressions. `app_version` here is the version that crashed.

> **Note:** If you choose to send a crash report from the screen, this event is also sent, even with **Share Usage Data** off.

| Field | Description | Example |
|-------|-------------|---------|
| `signal` | POSIX signal number | `11` |
| `signal_name` | Signal name | `"SIGSEGV"`, `"SIGABRT"`, `"SIGBUS"`, `"SIGFPE"` |
| `uptime_sec` | Seconds since application started | `3600` |
| `recorded_by` | `"watchdog"` when HelixScreen's supervisor recorded the crash because the app could not; absent otherwise | `"watchdog"` |
| `backtrace` | Stack frame addresses (hex) | `["0x0040abcd", "0x0040ef01"]` |
| `fault_addr` | The memory address the crash was caused by (hex) | `"0x0"` |
| `fault_code` | The operating system's code for the kind of fault | `1` |
| `fault_code_name` | That code's name | `"SEGV_MAPERR"` |
| `reg_pc`, `reg_sp`, `reg_lr`, `reg_bp` | Program counter, stack pointer, return address and frame pointer at the crash (hex addresses) | `"0x401000"` |
| `load_base` | Address HelixScreen's program was loaded at, so the other addresses can be matched to its code | `"0x400000"` |
| `crash_frame` | Where in HelixScreen's own code the crash happened: the first stack frame inside the program, as a distance from `load_base` (hex). Empty when no frame is inside the program. It is a position in the program file, not a memory address | `"0x1a2b3c"` |
| `memory_map` | The program files mapped into HelixScreen's own process (HelixScreen and its system libraries) with their address ranges. Each path is cut to the file name before sending, so no folder or account name leaves your device | `["00400000-00500000 r-xp ... helix-screen"]` |
| `extra_registers` | The processor registers that hold a function's saved state, in hex. Registers that pass data between functions are never sent, since they can hold part of a filename or other text at a crash | `{"x19": "0x7ffc0100"}` |

### Update Events

Recorded when the in-app updater runs. Tracks whether updates succeed or fail, helping us identify update reliability issues across different platforms.

| Field | Description | Example |
|-------|-------------|---------|
| `version`, `from_version` | The version being installed, and the one you had | `"1.2.0"` |
| `platform` | Hardware platform | `"pi"` |
| `reason` | For a failure, why, as a short fixed name | `"install_failed"` |
| `http_code`, `file_size`, `exit_code` | For a failure: the server's answer, the download size, the installer's exit code | `404` |
| `transfer_error`, `transfer_code`, `host` | For a failed download: the kind of network error, its number and the download server | `"timeout"` |
| `install_detail` | For a failed or undone install: up to 120 characters about what went wrong, with identifiers such as hostnames removed | `"no space left on device"` |

### Memory Snapshots

Recorded periodically (hourly) and at startup. Helps detect memory leaks on different platforms, especially resource-constrained devices.

| Field | Description | Example |
|-------|-------------|---------|
| `trigger` | What caused the snapshot | `"hourly"`, `"session_start"` |
| `uptime_sec` | Seconds since app started | `7200` |
| `rss_kb` | Physical memory used (KB) | `48320` |
| `vm_size_kb` | Virtual memory mapped (KB) | `142000` |
| `print_state` | What the printer was doing, as a number (0 idle, 1 printing, 2 paused, 3 complete, 4 canceled, 5 error) | `1` |
| `conn_state` | State of the connection to your printer's Moonraker, as a number (0 disconnected, 1 connecting, 2 connected, 3 reconnecting, 4 failed) | `2` |
| `conn_state_sec` | Seconds the connection has been in that state | `5400` |
| `klippy_state` | State Klipper reported, as a number (0 ready, 1 startup, 2 shutdown, 3 error; -1 none yet) | `0` |
| `display_sleep` | What the display is doing, as a number (0 awake, 1 dimmed, 2 to 5 asleep by one of four methods) | `0` |
| `display_sleep_sec` | Seconds the display has been in that state | `120` |
| `fd_count` | Number of files and sockets HelixScreen has open (Linux only) | `41` |
| `thread_count` | Number of threads HelixScreen is running (Linux only) | `18` |
| `vm_data_kb`, `vm_swap_kb`, `vm_peak_kb`, `vm_hwm_kb` | More of HelixScreen's memory figures, including swap and peaks (KB) | `60120` |
| `private_dirty_kb`, `private_clean_kb`, `shared_clean_kb`, `pss_kb` | How that memory is split between private and shared (KB, Linux only) | `21000` |
| `system_total_mb`, `system_available_mb` | The system's memory and how much is free (MB) | `112` |
| `malloc_*` | Figures from the memory allocator, to spot fragmentation (not on every platform) | `4096` |
| `top_overlay`, `top_modal` | Internal name of the pop-up screen and dialog on top | `"print_file_detail"` |
| `lv_timer_count`, `lv_anim_count`, `frames_rendered` | Running timers, animations and frames drawn since the last snapshot | `24` |
| `screensaver_active`, `awake_hold`, `job_holds_machine`, `awake_holds_lapsed` | Whether a screensaver runs, whether something keeps the screen awake, and whether a print does | `false` |
| `gcode_renderer_loaded`, `gcode_viewer_render_mode`, `gcode_watchdog_kicks` | State of the G-code preview | `true`, `1`, `0` |

### Memory Warnings

Recorded when free memory runs low or HelixScreen's own memory grows quickly (at most one per level every 5 minutes). They carry the same memory figures as a snapshot. At the `warning` and `critical` levels they also name the three processes using the most memory, since on a printer that shares its board with Klipper, HelixScreen is often not the one using it:

| Field | Description | Example |
|-------|-------------|---------|
| `level`, `reason`, `reason_code` | How serious it is and what tripped it | `"warning"` |
| `uptime_sec`, `rss_kb`, `system_available_mb` and other memory figures | Like a snapshot, plus `growth_5min_kb` (growth in 5 minutes) and `swap_pss_kb` | `19` |
| `print_state`, `active_panel`, `gcode_renderer_loaded` | What the printer and screen were doing | `1` |
| `top_processes` | Each program's name and its memory in MB. Names come only from fixed lists of known programs (HelixScreen, Klipper, Moonraker, camera streamers, printer makers' own screen programs, standard system services). Any other program is sent as `other`, because a program's name can be anything, including a person's or a computer's name. For a Python, Node or shell program, whose system name is just the interpreter, the name comes from a fixed list of printer services (`klipper`, `moonraker`, `obico`, `klipperscreen`, `crowsnest`, `octoapp`, `spoolman`), or is the interpreter's name (`python3`, `node`) when it is none of those. Arguments and paths are never sent | `[{"name": "klipper", "rss_mb": 210}]` |

### Hardware Profile

Recorded once per session. Helps us prioritize feature development and hardware support.

| Field | Description | Example |
|-------|-------------|---------|
| `printer.detected_model` | The saved printer model, chosen by you or detected. A model you added yourself is sent as `user_defined` | `"Voron 2.4"` |
| `printer.kinematics` | Motion system type | `"corexy"` |
| `mcus.primary` | Main MCU chip | `"stm32h723xx"` |
| `extruders.count` | Number of extruders | `1` |
| `fans.total` | Total fan count | `5` |
| `fans.names` | Fan object names | `["fan", "heater_fan hotend_fan"]` |
| `sensors.temperature_names` | Temperature sensor names | `["chamber", "mcu_temp"]` |
| `leds.names` | LED/neopixel names | `["neopixel sb_leds"]` |
| `steppers.names` | Stepper motor names | `["stepper_x", "stepper_y"]` |
| `macros.names` | G-code macro names | `["PRINT_START", "CLEAN_NOZZLE"]` |
| `printer_objects` | Klipper object list | `["toolhead", "bed_mesh"]` |
| `capabilities.*` | Boolean feature flags | `true`/`false` |
| `detection.detected_now`, `runner_up`, `contenders` | The model HelixScreen's detection names now, the next best, and the ones it cannot tell apart | `"Voron 2.4"` |
| `detection.confidence`, `margin` | That detection's score, and its lead over the next best | `85`, `9` |
| `detection.type_source` | Who set the saved model: `auto`, `preset` (installed package), `wizard`, `printer_manager`, `mismatch_prompt` or `unknown` | `"wizard"` |
| `detection.mismatch_decision`, `mismatch_answer` | Whether the "wrong printer type?" warning applies, and how you answered it (`keep`, `choose_model`, `closed`) | `"warn"`, `"keep"` |
| `detection.hostname_rule` | Which of our own hostname patterns matched. The hostname itself is never sent | `"voron"` |
| `detection.travel`, `declared_bed` | Axis limits and bed size in whole millimeters | `{"x_min": 0, "x_max": 350}` |

It also includes these:

| Field | Description | Example |
|-------|-------------|---------|
| `moonraker_is_local` | Whether HelixScreen runs on the same machine as Moonraker | `true` |
| `mcus.count`, `mcus.chips` | Number of control boards and their chips | `2` |
| `build_volume.x_mm`, `y_mm`, `z_mm` | Printable size in mm | `350` |
| `extruders.has_chamber_heater`, `has_heater_bed` | Heaters present | `true` |
| `fans.part_cooling`, `heater_fan`, `controller_fan`, `generic` | Fan counts by kind | `1` |
| `steppers.count`, `leds.count`, `leds.has_led_effects` | Motor and LED counts | `4` |
| `sensors.filament`, `load_cell`, `temperature_extra`, `accel`, `filament_names` | Sensor counts and filament sensor names | `1` |
| `probe.*` | Probe, bed mesh, QGL, Z-tilt and screws tilt support | `true` |
| `ams.type`, `unit_count`, `total_slots` | Filament system, when there is one | `"afc"`, `1`, `4` |
| `tools.count`, `is_multi_tool` | Number of tools | `1` |
| `macros.total_count`, `macros.has_*`, `led_macro_count` | Macro count and which kinds exist | `42` |
| `plugins.helix_plugin_installed` | Whether the HelixPrint plugin is installed | `false` |
| `display_backend` | How the screen is drawn | `"Framebuffer"` |

A model name you added yourself (a custom printer database entry) is never sent; it reads `user_defined`.

Hardware names (fans, sensors, macros, etc.) are firmware-defined identifiers from your Klipper configuration — not personally identifiable. No serial numbers, hostnames, or unique identifiers are collected.

### Settings Snapshot

Recorded once per session. Helps us understand user preferences so we can choose better default settings.

| Field | Description | Example |
|-------|-------------|---------|
| `theme` | Light or dark theme | `"dark"` |
| `brightness_pct` | Display brightness | `80` |
| `locale` | Language setting | `"en"` |
| `animations_enabled` | Whether animations are on | `true` |
| `spoolman_configured` | Whether a Spoolman server is connected | `true` |
| `theme_changed` | Whether you picked a theme other than the default | `false` |
| `multi_printer` | Whether more than one printer is set up | `false` |
| `screensaver_type` | The screensaver you picked, or `off` | `"maze"` |
| `theme_name` | The theme and mode | `"Nord (Dark)"` |
| `screensaver_timeout_sec`, `screen_blank_timeout_sec` | The screen dim and display sleep times (seconds) | `600` |
| `sound_enabled` | Whether sounds are on | `true` |
| `auto_update_channel` | Your update channel, as a number | `0` |
| `time_format` | `12h` or `24h` | `"24h"` |
| `home_widgets` | Internal names of the widgets on your Home screen. A plugin's widget reads `plugin_widget` | `["temperature", "camera"]` |

`spoolman_configured`, `theme_changed` and `multi_printer` are yes/no answers only. They tell us how many people use these features without needing a screen visit to prove it.

### Panel Usage

Recorded every 4 hours and when HelixScreen closes. Shows which screens are used, for how long, and which features get used, so we can focus improvement efforts.

Each report covers only the time since the previous one, not a running total, so a report never repeats activity we already received. If HelixScreen is interrupted (a power cut, for instance), the activity that had not been sent yet is saved on your device and sent the next time it starts.

| Field | Description | Example |
|-------|-------------|---------|
| `snapshot_seq` | Report number within this run, starting at 0 | `3` |
| `is_shutdown` | Whether this is the last report, sent as HelixScreen closes | `false` |
| `session_duration_sec` | Length of the period this report covers | `14400` |
| `overlay_open_count` | How many pop-up screens were opened in all | `7` |
| `printer.detected_model` | The saved printer model, the same value the Hardware Profile sends | `"Voron 2.4"` |
| `panel_time_sec` | Time spent on each panel in that period (seconds), including time with a pop-up screen on top or the display off | `{"home": 8000, "controls": 3200}` |
| `panel_visits` | Visit count per panel | `{"home": 42, "controls": 18}` |
| `overlay_visits` | How many times each pop-up screen was opened | `{"settings_sound_overlay": 2}` |
| `widget_interactions` | How many times each home-screen widget was tapped | `{"temperature": 5}` |
| `panel_active_sec` | Time each main screen was showing with nothing on top and the display on (seconds) | `{"home": 2400}` |
| `overlay_time_sec` | Time each pop-up screen was on top with the display on (seconds) | `{"camera_fullscreen": 900}` |
| `screen_idle_sec` | Time the display was dimmed, asleep or showing a screensaver (seconds) | `9000` |
| `modal_opens` | How many times each dialog opened | `{"job_queue_modal": 2}` |
| `alert_outcomes` | For each warning on a fixed list (door open at print start, no timelapse frames, file does not fit, color mismatch, empty filament slot, filament runout, spaghetti detected, print finished, update available, Klipper shutdown, chamber heater stalled): how often it appeared, and whether you went ahead with it, declined it (its cancel button), or dismissed it (tapping outside it, or Escape) | `{"door_open_before_print:shown": 2, "door_open_before_print:declined": 1}` |
| `camera_streams` | For the camera view, per camera software type (a fixed list, or `other`): how often a stream started, how often it failed to show a picture within 10 seconds, how many views reached each frame rate range, and the seconds spent on still-image fallback. No images, addresses or camera names | `{"ustreamer:starts": 3, "ustreamer:fps_10_20": 2}` |
| `tap_count` | How many short taps the screen took (no scrolls or drags) | `412` |
| `disabled_taps` | Taps on buttons that were grayed out at the time, by screen and HelixScreen's internal button name. A button name the app builds at run time is sent as `other` | `{"controls:btn_home_all": 2}` |
| `touch_misses` | Taps that landed on nothing tappable, by screen size class, display scale setting and how far the nearest button was (under 8, 8 to 24, 24 to 48 or over 48 display units, or none on screen). No touch positions are sent | `{"medium:auto:8-24": 3}` |
| `overlay_bounces`, `modal_bounces` | How many times each pop-up screen or dialog was closed within 3 seconds of opening, by the back button, a tap outside it or the Escape key. A close the app makes itself, or a button choice in a dialog, is not counted | `{"camera_fullscreen": 1}` |
| `feature_actions` | How many times each feature from a fixed list was used (see Feature Usage below) | `{"coach_run_started": 1, "macro_run_panel": 4}` |
| `feature_first_use_days` | For a feature on the list used for the first time, how many whole days after this screen first shared usage data. Sent once per feature, and again after you clear telemetry data | `{"coach_run_started": 12}` |

Screens, dialogs and widgets are recorded by HelixScreen's own internal names; a plugin's screens, dialogs and widgets are all recorded as `plugin_overlay`, `plugin_dialog` and `plugin_widget`. Feature use is a count against a fixed list built into HelixScreen. No file names, macro names, G-code, object names, spool details, typed text or settings values are recorded.

### Screensaver Usage

Recorded every 4 hours and when HelixScreen closes, only for a period in which a screensaver ran. Tells us which screensavers people keep, and which ones are too heavy for their printer so we can make them lighter. Like Panel Usage, each report covers only the time since the previous one. A preview from the Test button in Display settings is not counted.

| Field | Description | Example |
|-------|-------------|---------|
| `snapshot_seq` | Report number within this run, starting at 0 | `3` |
| `saver_shown_sec` | How long each screensaver was on screen in that period (seconds) | `{"maze": 5400}` |
| `saver_starts` | How many times each one started | `{"maze": 3}` |
| `saver_woke_by_touch` | How many times a touch ended it | `{"maze": 2}` |
| `saver_stopped_other` | How many times something else ended it: the screen going to sleep, a print finishing, a switch to another screensaver | `{"maze": 1}` |
| `saver_too_heavy` | How many times it was too heavy for your printer even at its lightest setting, so another one took over | `{"maze": 0}` |
| `saver_settled_levels` | How many runs ended at each setting, as name and level: 0 is the full effect, higher numbers are lighter | `{"maze:1": 3}` |

When every screensaver is too heavy for your printer, a plain black screen shows instead and is counted as `black_screen`.

### Performance Snapshots

Recorded every hour, and once more when HelixScreen closes. Measures UI responsiveness so we can identify and fix slow panels across different hardware.

| Field | Description | Example |
|-------|-------------|---------|
| `frame_time_p50_ms` | Median frame render time (ms) | `8` |
| `frame_time_p95_ms` | 95th percentile frame time (ms) | `16` |
| `frame_time_p99_ms` | 99th percentile frame time (ms) | `28` |
| `dropped_frame_count` | Frames slower than 33ms | `42` |
| `total_frame_count` | Frames sampled in the same window as the dropped count | `1024` |
| `worst_panel`, `worst_panel_p95_ms` | Panel with highest frame times, and its 95th percentile | `"temperature"`, `40` |
| `panels` | Per screen: typical and slowest frame times, frame count and share over 33ms | `{"home": {"p95_ms": 16}}` |
| `snapshot_seq`, `is_shutdown` | Report number, and whether it was sent as HelixScreen closed | `3`, `false` |
| `gl_renderer`, `gl_software`, `gl_driver`, `gl_version`, `gpu_denylisted` | The graphics renderer, as in session events, once a 3D preview has been shown in this launch (never the stored value from an earlier launch) | `"V3D 4.2"`, `false` |

No user content is included — just timing data about how smoothly the UI renders.

### Feature Usage

Counted in Panel Usage as `feature_actions`: how many times each feature on a fixed list was used in the period. Only the count is sent, never what the feature acted on. The list:

| Name | Counted when |
|------|--------------|
| `coach_run_started`, `coach_result_shown`, `coach_result_saved` | A First-Layer Coach print starts, its result shows, its result is saved |
| `pa_tower_started` | A pressure advance tower print starts |
| `belt_tension_compared` | A Belt Balance run finishes with a comparison |
| `calibration_run_started` | A guided calibration run starts |
| `dryer_started_ams`, `dryer_started_chamber`, `dryer_started_bed` | Filament drying starts in a filament unit, the chamber, or on the bed |
| `spool_tag_paired` | A spool tag is paired with a slot |
| `spool_label_printed`, `spool_label_failed` | A spool label prints, or fails to |
| `filament_mapping_confirmed` | A slot-to-tool mapping is confirmed before a print |
| `filament_purge` | A purge runs from the screen |
| `filament_load_ui`, `filament_unload_ui` | A filament load or unload is started from the screen |
| `slot_edit_saved` | A filament slot's edits are saved |
| `home_layout_edited` | The home screen layout is changed in Edit Mode |
| `plr_recovery_offered` | A resume after a power loss is offered |
| `plr_recovery_resumed`, `plr_recovery_discarded` | The interrupted print is resumed, or discarded |
| `plr_recovery_guided_started`, `plr_recovery_guided_resumed` | The guided resume opens, and resumes the print |
| `printer_switched` | The screen is switched to another printer |
| `reprint_from_status`, `reprint_from_history` | A finished print is started again from the print status screen or from history |
| `job_queue_added`, `job_queue_started` | A file is added to the job queue, a queued job is started |
| `exclude_object_during_print`, `exclude_object_before_start` | Objects are excluded during a print, or before it starts |
| `timelapse_played` | A timelapse video is played |
| `macro_run_panel`, `macro_run_home` | A macro runs from the Macros screen, or from a home-screen macro button |
| `console_command_sent` | A command is sent from the console |
| `host_terminal_session` | A host terminal session opens |
| `theme_saved` | A theme is saved in the theme editor |
| `helix_plugin_installed` | The HelixPrint plugin is installed from the screen |
| `web_setup_layout_applied`, `web_setup_settings_applied`, `web_setup_materials_applied`, `web_setup_theme_saved`, `web_setup_zoffset_applied`, `web_setup_devices_applied`, `web_setup_leds_applied`, `web_setup_labels_applied` | A change is saved from the matching Web Setup page |

The three yes/no answers in the Settings Snapshot round this out.

### Settings Changes

Recorded when you change a setting, batched over a 30-second window. Helps us understand which default settings people change most, so we can pick better defaults.

| Field | Description | Example |
|-------|-------------|---------|
| `setting` | Setting name | `"theme"`, `"brightness"` |
| `old_value` | Previous value | `"dark"` |
| `new_value` | New value | `"light"` |

Only enumerated category values are recorded (e.g., theme names, brightness percentages). No free-text or user-entered content.

A change of printer model, whether chosen or detected, is recorded as `printer_type` with the model names; a model you added yourself reads `user_defined`.

### Connection Stability

Recorded every 4 hours and when HelixScreen closes. Helps us understand connection reliability across different setups. Like Panel Usage, each report covers only the time since the previous one.

| Field | Description | Example |
|-------|-------------|---------|
| `snapshot_seq` | Report number within this run | `3` |
| `session_duration_sec` | Length of the period this report covers | `14400` |
| `connect_count` | Times connected to printer | `3` |
| `disconnect_count` | Times disconnected | `2` |
| `total_connected_sec` | Connected time | `13800` |
| `total_disconnected_sec` | Disconnected time | `600` |
| `longest_disconnect_sec` | Longest single outage (an outage that spans two reports is measured from its real start) | `420` |
| `klippy_error_count` | Klippy error events | `1` |
| `klippy_shutdown_count` | Klippy shutdowns | `0` |

### Print Start Context

Recorded when a print begins. Helps us understand slicer usage and file characteristics.

| Field | Description | Example |
|-------|-------------|---------|
| `source` | Whether you started the print on this screen (`in_app`) or elsewhere (`external`) | `"in_app"` |
| `has_thumbnail` | Whether file has thumbnail | `true` |
| `file_size_bucket` | File size range | `"1-10MB"` |
| `slicer` | Slicer software used | `"PrusaSlicer"` |
| `estimated_duration_bucket` | The slicer's time estimate as a range | `"1-4hr"` |
| `tool_count_used` | Number of tools the printer has | `1` |
| `ams_active` | Whether a filament system is connected | `true` |

No filenames are collected. File size is bucketed, not exact.

### Filament Operations

Recorded when a multi-material system (AFC, Happy Hare, ACE, CFS and the others) finishes a load, unload or tool change. Helps us see how often these fail, on which system, and whether a release made it better or worse.

| Field | Description | Example |
|-------|-------------|---------|
| `backend` | The kind of multi-material system, as in the hardware profile | `"afc"` |
| `op` | `load`, `unload` or `tool_change` | `"tool_change"` |
| `outcome` | `success`, `failed` or `aborted` (you canceled it) | `"failed"` |
| `error_class` | For a failure, one value from a fixed list: `sensor_timeout`, `jam`, `hub`, `toolhead_sensor`, `backend_error`, `other`; `none` otherwise | `"hub"` |
| `duration_bucket` | How long it took, as a range | `"30-60s"` |
| `during_print` | Whether a print was running | `true` |
| `count` | How many operations alike in every other field this event counts | `42` |

Lane names, spool details and the system's own messages are never sent: HelixScreen works out `error_class` on the device. Successful operations are counted together and sent as one event per kind every few hours, so a long multicolor print adds a handful of events rather than hundreds. A failure is sent when it happens; the same failure repeating within 5 minutes, or beyond 50 failures in one session, is counted into the next event like it instead.

### Calibration Outcomes

Recorded when a step of the guided calibration run ends. Helps us see which calibrations finish, which people stop, and which fail.

| Field | Description | Example |
|-------|-------------|---------|
| `type` | Which calibration, by its fixed name (`z_offset`, `heaters`, `bed_mesh`, `input_shaper`, and so on) | `"input_shaper"` |
| `outcome` | `completed`, `aborted` (stopped or skipped) or `failed` | `"failed"` |
| `failure_class` | For a failure, one value from the same fixed list as print outcomes; `none` otherwise | `"accelerometer"` |
| `duration_bucket` | How long the step ran, as a range | `"5-15min"` |

Measured results (shaper frequencies, PID values, offsets, meshes) stay on your printer.

### Setup Wizard Runs

Recorded when the setup wizard finishes. Helps us see which setup steps people get stuck on.

| Field | Description | Example |
|-------|-------------|---------|
| `furthest_step` | The furthest wizard step shown, by its fixed name (`touch_calibration`, `language`, `wifi`, `connection`, `telemetry`, and so on) | `"connection"` |
| `abandoned_step` | For a run that never finished, the step it stopped on; empty for a finished run | `"wifi"` |
| `completed` | Whether the run finished | `true` |
| `duration_sec` | Seconds from the first step to the finish, or to the last step shown | `300` |
| `attempt` | Which run this was on this screen, counting from 1 | `1` |

Telemetry is off until you turn it on, and the switch is near the end of the wizard. So the run is kept on your device while it happens, and sent only if you turn telemetry on. A run that ended early, such as when the screen restarted mid-setup, is sent only once a later run ends with telemetry on. If you finish without turning it on, the record is deleted.

### Error Events

Recorded when a non-fatal error occurs (rate-limited to avoid excessive data). Helps us identify common issues that users may never report.

| Field | Description | Example |
|-------|-------------|---------|
| `category` | Error category | `"moonraker_api"` |
| `code` | Error code | `"timeout"` |
| `context` | What was being attempted | `"get_printer_objects"` |
| `uptime_sec` | Seconds since HelixScreen started | `3600` |

When the screen freezes (`ui` / `main_loop_hang`), the event also says what was on screen, which graphics renderer was drawing, and what the UI thread was doing:

| Field | Description | Example |
|-------|-------------|---------|
| `active_panel` | The main panel shown, as a number | `3` |
| `active_overlay` | The screen open on top of it, if any, by its internal name | `"print_file_detail"` |
| `gl_renderer` | Graphics renderer name, as in session events, once one has been used in this launch | `"llvmpipe"` |
| `gl_software` | Whether that renderer draws on the CPU | `true` |
| `mem_available_mb` | Memory the system had free (MB) | `19` |
| `pressure_level` | HelixScreen's memory pressure level (`none`, `elevated`, `warning`, `critical`) | `"critical"` |
| `major_faults` | How many times HelixScreen has had to read memory back from storage since it started; a fast climb means the system is short of memory rather than busy | `81234` |
| `main_state` | What the UI thread was doing when it froze: `R` running, `S` waiting, `D` waiting on storage | `"S"` |
| `main_wchan` | Where in the kernel the UI thread was waiting, under the kernel's own name for it (`futex` names are waits on another thread, `poll` names waits for input or the display); left out when the thread was running or the kernel gives the channel no name, since a kernel's numeric address is never sent | `"futex_do_wait"` |

### Skipped Background Work

Recorded every 4 hours when some background work was dropped because its screen had closed first, and once when HelixScreen closes. Helps us find crash risks.

| Field | Description | Example |
|-------|-------------|---------|
| `uptime_sec`, `is_shutdown` | How long HelixScreen had run, and whether it was closing | `3600`, `false` |
| `total_skips`, `other_count` | How many pieces of work were dropped | `4` |
| `tags` | HelixScreen's internal names for that work, each with a count | `[{"tag": "CrashReportModal::send_with_bundle", "count": 4}]` |

---

## What Is NOT Collected

HelixScreen **never** collects any of the following:

- **Filenames** or file paths (print jobs, G-code files, thumbnails)
- **Command lines** of other programs (a memory warning names a program by its short name or a name from a fixed list)
- **G-code content** (sliced files, macros, custom commands)
- **IP addresses** (local or public)
- **MAC addresses** or other network identifiers
- **Hostnames** (printer name, device name, Klipper instance name)
- **Usernames** or account credentials
- **Camera data** (images, video, webcam streams)
- **WiFi SSIDs** or network topology
- **Serial numbers** (printer, board, display)
- The **contents** of your configuration — parameter values, macro bodies, or G-code (only firmware-defined object *names* are collected, as shown in the Hardware Profile section above)
- **Moonraker API keys** or authentication tokens
- **Email addresses** or contact information

---

## How Telemetry Stays Anonymous

Each HelixScreen installation generates a random UUID v4 identifier on first launch. This UUID is used **only** to correlate events from the same device across sessions (so we can track things like "devices that crash also tend to have shorter print times"). The UUID itself **never leaves your device**. Because the ID stays the same from one report to the next, we can tell that two reports came from the same device, but not whose it is.

Instead, before including the device identifier in any event, HelixScreen computes a **double SHA-256 hash**:

```
device_id = SHA-256( SHA-256(uuid) + device_local_salt )
```

The salt is a second random UUID v4, also generated locally and stored alongside the original UUID. Both values stay on your device. The one exception is when you [delete your data](#how-to-delete-data-you-have-sent): HelixScreen then sends the salt and a hash of the UUID to prove the data is yours, and replaces both with new ones.

This double-hash design means:

- The transmitted `device_id` cannot be reversed to recover the original UUID
- Two devices with different salts will always produce different device IDs, even if they somehow generated the same UUID
- Nobody can link a device ID to your device without its local files, or a [debug bundle](PRIVACY_POLICY.md#46-crash-reports-and-debug-bundles-you-send) you sent

---

## Default State

Telemetry is **OFF by default**. Nothing is queued or transmitted until you explicitly enable it through the Settings panel (apart from the crash event that goes with a crash report you choose to send), and nothing you do while it is off is counted in a later report. The one record kept on your device while it is off is the setup wizard run in progress, described under Setup Wizard Runs above: it is deleted if you finish setup without turning telemetry on.

---

## How to Enable or Disable

1. Go to **Settings > System**
2. Find the **Share Usage Data** toggle
3. Toggle it on or off

When you disable telemetry:
- No new events are recorded
- No queued events are transmitted
- Previously queued events remain in the local queue (use "Clear All Events" to delete them)

When you re-enable telemetry:
- A new session event is recorded on the next app launch
- Print outcomes and crashes resume being recorded
- Any previously queued events will be included in the next transmission

---

## How to View Your Data

You can inspect exactly what HelixScreen has queued for transmission:

1. Go to **Settings > System**
2. Tap **View Telemetry Data**

This opens an overlay showing all queued events in their raw JSON format, which is exactly what would be sent to the server.

---

## How to Clear Your Data

To delete all locally queued telemetry events:

1. Go to **Settings > System > View Telemetry Data**
2. Tap **Clear All Events**

This permanently removes all queued events from your device, and the usage history file (the dates described under Local files below). Turning telemetry off deletes that file too. To delete events that were already sent, see the next section.

---

## How to Delete Data You Have Sent

1. Go to **Settings > System > View Telemetry Data**
2. Tap **Delete My Data**, then confirm

HelixScreen turns sharing off, clears the telemetry on the device, and asks our server to delete what the device has sent, debug bundles included. If the device is offline, it keeps trying until the request gets through. The screen shows whether the request has been sent. Deleting normally takes a day or two after that.

Some things stay:

- **Our dashboard's copy** of the events, until it expires 90 days after we received it
- **Crash reports** you chose to send, which are public GitHub issues
- **Monthly totals**, which hold no device ID

**Delete your data before you wipe or replace the device's storage.** Only the device can prove which data is its own. After a wipe, the old data stays until it reaches its [age limit](PRIVACY_POLICY.md#8-data-retention).

---

## Data Retention and Transmission

### Local Queue
- Events are stored locally in telemetry_queue.json in your config directory
- Maximum **100 events** in the queue; when the limit is reached, a new usage or connection report is first combined with a report of the same kind already waiting, and otherwise the oldest other event is dropped to make room. Only if the queue holds nothing else that can be dropped is the new report discarded
- Queue persists across application restarts
- Activity that has been counted but not yet put in a report is saved to telemetry_snapshot.json in your config directory about once an hour and deleted when HelixScreen closes normally

### Transmission
- Events are sent via **HTTPS POST** to `https://telemetry.helixscreen.org/v1/events`
- Batched in groups of up to **20 events** per request
- The first send is about a minute after HelixScreen starts and connects; after that it sends at most once every **24 hours**
- On failure, exponential backoff is applied (doubling interval, capped at 7 days)
- On success, sent events are removed from the local queue
- User-Agent header includes the HelixScreen version (e.g., `HelixScreen/1.2.0`)

---

## Why We Collect This Data

Telemetry helps us make HelixScreen better in specific, measurable ways:

- **Hardware landscape**: Knowing which platforms and display resolutions are most common helps us prioritize testing and optimization
- **Print success rates**: Understanding failure patterns across the user base helps us identify and fix issues that affect real prints
- **Crash regressions**: Crash reports with backtraces let us catch and fix bugs that might only appear on specific hardware or under specific conditions
- **Memory profiling**: Detect memory issues on resource-constrained devices like Pi Zero
- **Hardware census**: Understand what printers and features are in use to prioritize development
- **UI engagement**: Know which features are actually used to focus improvement efforts
- **UI performance**: Identify janky panels and frame drops across different hardware
- **Feature usage**: Understand which features users have never discovered
- **Settings insight**: Learn which defaults work and which get changed immediately
- **Connection reliability**: Identify and fix connectivity issues across different setups
- **Error patterns**: Find and fix silent errors that users may never report
- **Development priorities**: Aggregate usage data helps us focus engineering effort where it matters most

We believe in earning trust through transparency. That is why the telemetry system is opt-in, the data is viewable, and this document exists.

---

## Technical Details

For developers and the technically curious:

- **Implementation**: handled by the telemetry and crash-handling modules built into HelixScreen itself — no external agents, scripts, or third-party trackers are involved
- **Crash handling**: written to keep working even while the app is crashing, so a crash is still captured and queued for sending
- **Schema version**: `3` (all events include `schema_version` for forward compatibility)
- **Local files**: telemetry_device.json (UUID + salt) in HelixScreen's state directory, kept out of the printer config folder that web UIs show and config backups upload (on a Raspberry Pi `/var/lib/helixscreen`, on printers the `helixscreen-state` directory beside the install); telemetry_usage_history.json in the same state directory, holding the setup wizard run in progress (kept even with telemetry off, deleted if you finish without turning it on) and otherwise dates only: the day this screen first shared usage data, the day each listed feature was first used, and the last day of a First-Layer Coach, pressure advance tower or guided calibration run; telemetry_queue.json (event queue) and telemetry_snapshot.json (usage not yet reported) in the config directory; the enabled state is a setting in settings.json
- **Privacy policy**: [PRIVACY_POLICY.md](PRIVACY_POLICY.md)
