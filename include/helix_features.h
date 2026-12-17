// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file helix_features.h
 * @brief The default of every HELIX_HAS_* feature gate, in one place.
 *
 * An undefined identifier in `#if` evaluates to 0, so a build that forgot to pass a gate
 * would compile its feature out with no error. Every build force-includes this header
 * (through lvgl_pch.h), and each one passes -D only for a gate it changes: the Makefile
 * per platform (mk/cross.mk), the Android CMakeLists, the ESP32 firmware's helixapp
 * CMakeLists. scripts/check_feature_gates.py keeps every tested gate declared here and
 * every default under its own #ifndef.
 *
 * Presence flags the build sets by probing the host (HELIX_HAS_SOUND, HELIX_HAS_ALSA,
 * HELIX_HAS_SYSTEMD, ...) and flags derived from the platform (HELIX_HAS_CAMERA in
 * lv_conf.h) are not defaults and do not belong here.
 */

#pragma once

// Label printing (Brother QL, Phomemo, Niimbot, MakeID).
#ifndef HELIX_HAS_LABEL_PRINTER
#define HELIX_HAS_LABEL_PRINTER 1
#endif

// Vendor filament systems tied to one printer family. AFC and Happy Hare are
// user-installable Klipper add-ons that can appear on any printer, so they have no gate.
#ifndef HELIX_HAS_CFS
#define HELIX_HAS_CFS 1
#endif
#ifndef HELIX_HAS_IFS
#define HELIX_HAS_IFS 1
#endif
#ifndef HELIX_HAS_ACE
#define HELIX_HAS_ACE 1
#endif
#ifndef HELIX_HAS_QIDI
#define HELIX_HAS_QIDI 1
#endif
#ifndef HELIX_HAS_SNAPMAKER
#define HELIX_HAS_SNAPMAKER 1
#endif

// The 2D G-code renderer and the 3D bed-mesh renderer, code and runtime buffers.
#ifndef HELIX_HAS_GCODE_VIEWER
#define HELIX_HAS_GCODE_VIEWER 1
#endif
#ifndef HELIX_HAS_BED_MESH_3D
#define HELIX_HAS_BED_MESH_3D 1
#endif

// Image icons: PNGs drawn by the <icon> widget as masks, for plugins and for the user's
// own icon folder (prestonbrown/helixscreen#939).
#ifndef HELIX_HAS_IMAGE_ICONS
#define HELIX_HAS_IMAGE_ICONS 1
#endif

// The Lua plugin runtime. Its custom icons are image icons.
#ifndef HELIX_HAS_PLUGINS
#define HELIX_HAS_PLUGINS 1
#endif
#if HELIX_HAS_PLUGINS && !HELIX_HAS_IMAGE_ICONS
#error "HELIX_HAS_PLUGINS needs HELIX_HAS_IMAGE_ICONS"
#endif

// Timelapse viewing (list, download, playback). Capture control is plain JSON-RPC and
// is never gated.
#ifndef HELIX_HAS_TIMELAPSE_VIEWER
#define HELIX_HAS_TIMELAPSE_VIEWER 1
#endif

// The Belt Tension panel, which reads Klipper's /tmp results and so needs to run beside
// Klipper.
#ifndef HELIX_HAS_BELT_TUNER
#define HELIX_HAS_BELT_TUNER 1
#endif

// The home Toolhead widget and its preset editor.
#ifndef HELIX_HAS_TOOLHEAD_WIDGET
#define HELIX_HAS_TOOLHEAD_WIDGET 1
#endif

// The ultrawide side band: Motion beside Controls, the AMS panel beside Filament
// (include/ui_side_band.h).
#ifndef HELIX_HAS_SIDE_BAND
#define HELIX_HAS_SIDE_BAND 1
#endif

// The printer image tagger, the editor that places a photo's part callouts.
#ifndef HELIX_HAS_IMAGE_TAGGER
#define HELIX_HAS_IMAGE_TAGGER 1
#endif

// The font rungs above the authored tier ladder, reached only by a high-DPI scale factor.
#ifndef HELIX_HAS_HIDPI_FONTS
#define HELIX_HAS_HIDPI_FONTS 1
#endif

// The G-code console: the Advanced row, the console overlay and its settings, and the home
// Console widget.
#ifndef HELIX_HAS_CONSOLE
#define HELIX_HAS_CONSOLE 1
#endif

// Path sensors as ground truth for the drawn filament: the backends' IPathSensors, the rule
// that clamps the tip at an empty sensor, the canvas's sensor marks and "!", and the Sensors
// readout with its Device Ops row. Without it the canvas draws the tracked position alone.
#ifndef HELIX_HAS_PATH_SENSORS
#define HELIX_HAS_PATH_SENSORS 1
#endif

// Filament system statistics: the Statistics screen behind AMS device operations, its
// service counters and over-limit toast, and the Happy Hare save_variables and AFC afc_stats
// readers that feed them. The pause countdown has its own gate, below.
#ifndef HELIX_HAS_AMS_STATISTICS
#define HELIX_HAS_AMS_STATISTICS 1
#endif

// The pause countdown: "Heater off in 4:59", then "Idle timeout in ...", on the paused
// print card and the filament fault dialogs, from the deadlines Happy Hare 4.3
// publishes. Without it the line stays hidden.
#ifndef HELIX_HAS_PAUSE_COUNTDOWN
#define HELIX_HAS_PAUSE_COUNTDOWN 1
#endif

// Filament system device extras: Happy Hare 4.x's Device Ops controls (FlowGuard, sync
// feedback, fans), assigning a Spoolman spool to the next load with its sidebar line,
// the spool editor's TD-1 Measured row, and the buffer modal's Flow help. Without it
// those rows stay hidden.
#ifndef HELIX_HAS_AMS_DEVICE_EXTRAS
#define HELIX_HAS_AMS_DEVICE_EXTRAS 1
#endif

// Home page layout templates (Glance, Pro) and the picker that applies them. Without
// it every page follows the default table and the + adds an empty page.
#ifndef HELIX_HAS_LAYOUT_TEMPLATES
#define HELIX_HAS_LAYOUT_TEMPLATES 1
#endif

// The Host Terminal: a shell on the machine HelixScreen runs on, behind an opt-in setting
// in Advanced, with the libvterm emulator it draws through.
#ifndef HELIX_HAS_HOST_TERMINAL
#define HELIX_HAS_HOST_TERMINAL 1
#endif

// The Snake easter egg behind seven taps on the About page's printer name.
#ifndef HELIX_HAS_SNAKE_GAME
#define HELIX_HAS_SNAKE_GAME 1
#endif

// The Tool Map editor: the whole tool map and Endless Spool backups edited as one draft,
// with the backends' batch apply behind it.
#ifndef HELIX_HAS_TOOL_MAP_EDITOR
#define HELIX_HAS_TOOL_MAP_EDITOR 1
#endif

// Chinese and Japanese in the language list; a build without a CJK font face drops them.
#ifndef HELIX_HAS_CJK
#define HELIX_HAS_CJK 1
#endif
