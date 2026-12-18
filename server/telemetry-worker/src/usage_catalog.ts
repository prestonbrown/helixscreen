// SPDX-License-Identifier: GPL-3.0-or-later
// What each counted feature action means on the dashboard: its area, its label,
// and the funnels a run of actions forms. Every key in USAGE_ACTIONS has a row.

export interface CatalogEntry {
  area: string
  label: string
  /** First client version that counts this key; devices on older versions are not eligible. */
  since?: string
}

/** The first release that counts the keys marked with it, and overlay and dialog quick closes. */
export const FRICTION_CLIENT = "1.2.0-alpha.8"

export const USAGE_CATALOG: Record<string, CatalogEntry> = {
  coach_run_started: { area: "Calibration", label: "First-Layer Coach run" },
  coach_result_shown: { area: "Calibration", label: "First-Layer Coach result shown" },
  coach_result_saved: { area: "Calibration", label: "First-Layer Coach result saved" },
  pa_tower_started: { area: "Calibration", label: "Pressure advance tower" },
  belt_tension_compared: { area: "Calibration", label: "Belt tension compare" },
  calibration_run_started: { area: "Calibration", label: "Calibration run" },
  dryer_started_ams: { area: "Filament", label: "Dryer started (AMS)" },
  dryer_started_chamber: { area: "Filament", label: "Dryer started (chamber)" },
  dryer_started_bed: { area: "Filament", label: "Dryer started (bed)" },
  filament_mapping_confirmed: { area: "Filament", label: "Filament mapping confirmed" },
  filament_purge: { area: "Filament", label: "Filament purge" },
  filament_load_ui: { area: "Filament", label: "Filament load", since: FRICTION_CLIENT },
  filament_unload_ui: { area: "Filament", label: "Filament unload", since: FRICTION_CLIENT },
  slot_edit_saved: { area: "Filament", label: "Slot edit saved", since: FRICTION_CLIENT },
  spool_tag_paired: { area: "Spools", label: "Spool tag paired" },
  spool_label_printed: { area: "Spools", label: "Spool label printed" },
  spool_label_failed: { area: "Spools", label: "Spool label failed" },
  plr_recovery_offered: { area: "Power-loss recovery", label: "Recovery offered", since: FRICTION_CLIENT },
  plr_recovery_resumed: { area: "Power-loss recovery", label: "Interrupted print resumed", since: FRICTION_CLIENT },
  plr_recovery_guided_started: { area: "Power-loss recovery", label: "Guided resume opened", since: FRICTION_CLIENT },
  plr_recovery_guided_resumed: { area: "Power-loss recovery", label: "Guided resume resumed the print", since: FRICTION_CLIENT },
  plr_recovery_discarded: { area: "Power-loss recovery", label: "Interrupted print discarded", since: FRICTION_CLIENT },
  reprint_from_status: { area: "Printing", label: "Reprint from the status screen" },
  reprint_from_history: { area: "Printing", label: "Reprint from history" },
  job_queue_added: { area: "Printing", label: "Job added to the queue" },
  job_queue_started: { area: "Printing", label: "Queued job started" },
  exclude_object_during_print: { area: "Printing", label: "Object excluded during a print" },
  exclude_object_before_start: { area: "Printing", label: "Object excluded before the start" },
  timelapse_played: { area: "Printing", label: "Timelapse played" },
  macro_run_panel: { area: "Console and macros", label: "Macro run from the macro panel" },
  macro_run_home: { area: "Console and macros", label: "Macro run from a home widget" },
  console_command_sent: { area: "Console and macros", label: "Console command sent" },
  host_terminal_session: { area: "Console and macros", label: "Host terminal session" },
  theme_saved: { area: "Customization", label: "Theme saved" },
  home_layout_edited: { area: "Customization", label: "Home layout edited", since: FRICTION_CLIENT },
  printer_switched: { area: "Customization", label: "Printer switched", since: FRICTION_CLIENT },
  helix_plugin_installed: { area: "Customization", label: "Helix plugin installed" },
  web_setup_layout_applied: { area: "Web Setup", label: "Layout applied" },
  web_setup_settings_applied: { area: "Web Setup", label: "Settings applied" },
  web_setup_materials_applied: { area: "Web Setup", label: "Materials applied" },
  web_setup_theme_saved: { area: "Web Setup", label: "Theme saved" },
  web_setup_zoffset_applied: { area: "Web Setup", label: "Z offset applied" },
  web_setup_devices_applied: { area: "Web Setup", label: "Devices applied" },
  web_setup_leds_applied: { area: "Web Setup", label: "LEDs applied" },
  web_setup_labels_applied: { area: "Web Setup", label: "Labels applied" },
}

export interface Funnel {
  id: string
  label: string
  /** Action keys in the order a person reaches them. */
  steps: string[]
}

export const FUNNELS: Funnel[] = [
  { id: "coach", label: "First-Layer Coach", steps: ["coach_run_started", "coach_result_shown", "coach_result_saved"] },
  { id: "job_queue", label: "Job queue", steps: ["job_queue_added", "job_queue_started"] },
  { id: "plr", label: "Power-loss recovery", steps: ["plr_recovery_offered", "plr_recovery_resumed"] },
]
