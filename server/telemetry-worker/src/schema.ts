// SPDX-License-Identifier: GPL-3.0-or-later
// One declaration per Analytics Engine point kind (the `index1` value). The
// writer in analytics.ts fills blob and double arrays from these tables, and
// queries ask for columns through col(kind, field) instead of literal blobN.
//
// Slots are positions in stored rows, and rows are read by position for 90
// days. A column never moves; new fields take the next free slot (blobs 13-20,
// doubles 9-20). A retired column leaves its slot empty.

export type FieldType = "blob" | "double";

export type EventRecord = Record<string, unknown>;

type ReadFn = (event: EventRecord, item?: EventRecord) => unknown;

/**
 * Pulls one column's raw value out of an event. `item` is the element a
 * fan-out kind iterates over (a panel, a widget, one settings change).
 * `paths` are the client fields it reads, in ColumnDef.paths notation, and
 * `fallback` says they are tried in order (see ColumnDef.fallback).
 */
export type Reader = ReadFn & { readonly paths: readonly string[]; readonly fallback: boolean };

export interface ColumnDef {
  /** Stable logical name used by col(); the client's JSON key where one exists. */
  field: string;
  type: FieldType;
  /** 1-based position in the blobs or doubles array. */
  slot: number;
  /** Accessor for columns that are not a plain `event[field]`. */
  read?: Reader;
  /**
   * The client JSON fields this column is written from, as dotted paths: `*`
   * stands for every key of a map (panel names, overlay ids) and `[]` for
   * every element of an array. A reader declares its own; a plain column
   * reads `[field]`. The contract test holds the client's event fixtures to
   * these and to R2_ONLY.
   */
  paths: readonly string[];
  /**
   * True when `paths` is a precedence list: a later path is read only while
   * every earlier one is absent, so an event carrying an earlier path does not
   * have the later ones written. False when every path feeds the value.
   */
  fallback: boolean;
}

export interface PointKind {
  /** The `index1` value. */
  kind: string;
  columns: ColumnDef[];
}

export const MAX_SLOT = 20;

// Mirrors src/update/install_provenance.cpp; "unknown" is what the client sends
// for a missing marker.
const INSTALL_SOURCES = ["helix-installer", "kiauh", "helper-script", "curl", "other", "unknown"];
const HOST_MODS = ["forge_x", "zmod", "klipper_mod", "cosmos", "paxx", "simple_af", "rinkhals", "none"];
// Mirrors src/diagnostics/telemetry_manager_context.cpp#gcode_render_mode_name.
const GCODE_RENDER_MODES = ["auto", "3d", "2d", "thumbnail"];
// Mirrors src/diagnostics/telemetry_outcomes.cpp#failure_class_name.
const FAILURE_CLASSES = [
  "none",
  "thermal_runaway",
  "heater",
  "mcu_shutdown",
  "emergency_stop",
  "driver",
  "homing_probe",
  "move",
  "accelerometer",
  "config",
  "gcode_error",
  "runout",
  "filament_system",
  "timeout",
  "klippy_shutdown",
  "other",
  "unknown",
];
const CANCEL_ORIGINS = ["in_app", "external"];

/** helix::alerts::Alert keys in order (HELIX_ALERT_IDS, include/system/alert_outcomes.h). */
export const ALERT_IDS = [
  "door_open_before_print",
  "no_timelapse_frames",
  "file_does_not_fit",
  "color_mismatch",
  "empty_slot_block",
  "filament_runout",
  "spaghetti_detected",
  "print_complete",
  "update_available",
  "klippy_shutdown",
  "chamber_stall",
];

/** Webcam services the client names (kServiceUnits, src/api/webcam_service_health.cpp), plus "other". */
export const CAMERA_SERVICES = [
  "mjpegstreamer",
  "mjpegstreameradaptive",
  "ustreamer",
  "camerastreamer",
  "uv4lmjpeg",
  "webrtccamerastreamer",
  "webrtcgo2rtc",
  "webrtcmediamtx",
  "hlsstream",
  "other",
];

/** helix::UiBreakpoint names in order (kBreakpointNames, include/core/breakpoint.h). */
export const UI_BREAKPOINTS = ["micro", "tiny", "small", "medium", "large", "xlarge", "xxlarge"];
/** Distance ranges a touch miss is reported under (kMissBuckets, include/system/tap_telemetry_keys.h). */
export const MISS_BUCKETS = ["0-8", "8-24", "24-48", "48+", "none"];

/** helix::wizard::StepId in order, as telemetry_key() names them (include/wizard_step.h). */
export const WIZARD_STEPS = [
  "touch_calibration",
  "language",
  "appearance",
  "region_units",
  "screen_power",
  "wifi",
  "connection",
  "printer_identify",
  "heater_select",
  "fan_select",
  "ams_identify",
  "led_select",
  "filament_sensor",
  "preferences",
  "summary",
  "telemetry",
  "calibration",
];
// Mirrors the telemetry_slug column of kAmsTypeTraits (include/ams_types.h).
const AMS_TYPE_SLUGS = [
  "unknown",
  "happy_hare",
  "afc",
  "ace",
  "tool_changer",
  "ifs",
  "cfs",
  "snapmaker",
  "qidi_box",
  "openams",
  "indx",
  "lane_status",
];
// Mirror src/diagnostics/telemetry_outcomes.cpp: filament_op_name, filament_op_outcome_name,
// filament_op_error_name; the buckets mirror TelemetryManager::bucket_short_duration.
const FILAMENT_OPS = ["load", "unload", "tool_change"];
const FILAMENT_OP_OUTCOMES = ["success", "failed", "aborted"];
const FILAMENT_OP_ERRORS = ["none", "sensor_timeout", "jam", "hub", "toolhead_sensor", "backend_error", "other"];
// Mirrors the step ids of src/printer/calibration_catalog.cpp.
const CALIBRATION_TYPES = [
  "belt_tension",
  "cutter",
  "z_offset",
  "heaters",
  "bed_mesh",
  "input_shaper",
  "pressure_advance",
  "belt_compare",
  "bed_screws",
  "tool_offsets",
  "vertical_artifact",
  "pa_tuning",
  "vibration_check",
];
const CALIBRATION_OUTCOMES = ["completed", "aborted", "failed"];
// Mirrors HELIX_USAGE_ACTIONS in include/system/usage_actions.h (contract test).
export const USAGE_ACTIONS = [
  "coach_run_started",
  "coach_result_shown",
  "coach_result_saved",
  "pa_tower_started",
  "belt_tension_compared",
  "calibration_run_started",
  "dryer_started_ams",
  "dryer_started_chamber",
  "dryer_started_bed",
  "spool_tag_paired",
  "spool_label_printed",
  "spool_label_failed",
  "filament_mapping_confirmed",
  "filament_purge",
  "filament_load_ui",
  "filament_unload_ui",
  "slot_edit_saved",
  "home_layout_edited",
  "plr_recovery_offered",
  "plr_recovery_resumed",
  "plr_recovery_guided_started",
  "plr_recovery_guided_resumed",
  "plr_recovery_discarded",
  "printer_switched",
  "reprint_from_status",
  "reprint_from_history",
  "job_queue_added",
  "job_queue_started",
  "exclude_object_during_print",
  "exclude_object_before_start",
  "timelapse_played",
  "macro_run_panel",
  "macro_run_home",
  "console_command_sent",
  "host_terminal_session",
  "theme_saved",
  "helix_plugin_installed",
  "web_setup_layout_applied",
  "web_setup_settings_applied",
  "web_setup_materials_applied",
  "web_setup_theme_saved",
  "web_setup_zoffset_applied",
  "web_setup_devices_applied",
  "web_setup_leds_applied",
  "web_setup_labels_applied",
];
const SHORT_DURATION_BUCKETS = ["<10s", "10-30s", "30-60s", "1-2min", "2-5min", "5-15min", "15-60min", "1hr+"];

// ---------- Readers ----------

const reads = (paths: readonly string[], fn: ReadFn, fallback = false): Reader =>
  Object.assign(fn, { paths, fallback });

const section = (v: unknown): EventRecord => (v ?? {}) as EventRecord;

/** `event[sec][key]`, then each flat key in order; null and undefined fall through. */
const nested = (sec: string, key: string, ...flatKeys: string[]): Reader =>
  reads(
    [`${sec}.${key}`, ...flatKeys],
    (e) => {
      const v = section(e[sec])[key];
      if (v !== undefined && v !== null) return v;
      for (const k of flatKeys) {
        if (e[k] !== undefined && e[k] !== null) return e[k];
      }
      return undefined;
    },
    true,
  );

/** A value from a fixed list, "unknown" for anything else a client sends, undefined when absent. */
const allowlisted = (read: Reader, allowed: readonly string[]): Reader =>
  reads(
    read.paths,
    (e, item) => {
      const v = read(e, item);
      if (v === undefined || v === null || v === "") return undefined;
      return allowed.includes(String(v)) ? v : "unknown";
    },
    read.fallback,
  );

/** @p read when its value matches @p shape, else "other". */
const shaped = (read: Reader, shape: RegExp): Reader =>
  reads(
    read.paths,
    (e, item) => {
      const v = read(e, item);
      if (v === undefined || v === null || v === "") return undefined;
      return shape.test(String(v)) ? v : "other";
    },
    read.fallback,
  );

/** A screen, dialog or control id from the client's ui_xml names. */
const ID_SHAPE = /^[a-z0-9_]{1,48}$/;
/** A crash frame: a hex offset from the binary's load base. */
const CRASH_FRAME_SHAPE = /^0x[0-9a-f]{1,16}$/;

const firstOf = (...readers: Reader[]): Reader =>
  reads(
    readers.flatMap((r) => r.paths),
    (e, item) => {
      for (const r of readers) {
        const v = r(e, item);
        if (v !== undefined && v !== null) return v;
      }
      return undefined;
    },
    readers.every((r) => r.fallback),
  );

const flat = (key: string): Reader => reads([key], (e) => e[key], true);

/**
 * A count or id where 0 is a real value, stored as value + 1 so that 0 means
 * absent: the writer stores a missing double as 0. A negative value (the
 * client's "none yet") is stored as absent too.
 */
const plusOne = (key: string): Reader =>
  reads([key], (e) => {
    const v = e[key];
    return typeof v === "number" && v >= 0 ? v + 1 : undefined;
  });

/** A yes/no field stored as 2 for yes and 1 for no, so that 0 means absent. */
const yesNoPlusOne = (key: string): Reader =>
  reads([key], (e) => {
    const v = e[key];
    return typeof v === "boolean" ? (v ? 2 : 1) : undefined;
  });

/** `item[key]`, where the fan-out built the item from the client fields `paths`. */
const fromItem = (key: string, ...paths: string[]): Reader =>
  reads(paths, (_e, item) => item?.[key]);

/** fromItem stored as value + 1, as plusOne stores an event field. */
const itemPlusOne = (key: string, ...paths: string[]): Reader =>
  reads(paths, (_e, item) => {
    const v = item?.[key];
    return typeof v === "number" && v >= 0 ? v + 1 : undefined;
  });

const appVersion = nested("app", "version", "app_version", "version");
// The hardware profile's detected model, which panel_usage carries for every usage kind.
const usagePrinterModel = nested("printer", "detected_model", "printer_model");
const appPlatform = nested("app", "platform", "app_platform", "platform");
const appBoard = nested("app", "board", "app_board", "board");

const klipperVersion = nested("printer", "klipper_version");
const sentHostMod = allowlisted(nested("app", "host_mod"), HOST_MODS);
/**
 * The host's firmware mod. A Snapmaker U1 is named from its Klipper version ("2.1.2-paxx12-25"),
 * since most of them run an app that sends no host_mod; one without that tag has none.
 */
const hostMod: Reader = reads(
  [...sentHostMod.paths, ...klipperVersion.paths],
  (e, item) => {
    const sent = sentHostMod(e, item);
    const version = klipperVersion(e, item);
    if (appPlatform(e, item) !== "snapmaker-u1" || !version) return sent;
    return String(version).includes("-paxx") ? "paxx" : (sent ?? "none");
  },
  true,
);

// Update events carry two versions, so neither reads the envelope's app_version.
const targetVersion = flat("version");
const fromVersion = flat("from_version");

const themeNameSource = firstOf(flat("theme_name"), nested("app", "theme", "theme"));
const themeName: Reader = reads(themeNameSource.paths, (e) => themeNameSource(e) ?? "", true);

const darkLightTheme: Reader = reads(
  ["theme", ...themeName.paths],
  (e) => {
    if (e.theme !== undefined && e.theme !== null) return e.theme;
    const name = String(themeName(e));
    return name.includes("(Dark)") ? "dark" : name.includes("(Light)") ? "light" : "";
  },
  true,
);

/** "1" / "0" / "": a boolean that is "" for clients too old to report it. */
const triState = (read: Reader): Reader =>
  reads(
    read.paths,
    (e, item) => {
      const v = read(e, item);
      return v === undefined || v === null ? "" : v ? "1" : "0";
    },
    read.fallback,
  );

const SENSOR_COUNT_PATHS = [
  "sensors.filament",
  "sensors.temperature_extra",
  "sensors.color",
  "sensors.accel",
  "sensors.count",
  "sensor_count",
];

const hardwareSensorCount: Reader = reads(SENSOR_COUNT_PATHS, (e) => {
  const sensors = section(e.sensors);
  const sum =
    Number(sensors.filament ?? 0) +
    Number(sensors.temperature_extra ?? 0) +
    Number(sensors.color ?? 0) +
    Number(sensors.accel ?? 0);
  return sum || Number(sensors.count ?? e.sensor_count ?? 0);
});

// Bit order: 0=chamber, 1=accelerometer, 2=firmware_retraction,
// 3=exclude_object, 4=timelapse, 5=klippain_shaketune, 6=speaker, 7=probe,
// 8=led, 9=filament_sensor, 10=multi_extruder, 11=ams, 12=heater_bed.
const CAPABILITY_BITS = [
  "has_chamber",
  "has_accelerometer",
  "has_firmware_retraction",
  "has_exclude_object",
  "has_timelapse",
  "has_klippain_shaketune",
  "has_speaker",
];

const CAPABILITY_PATHS = [
  ...CAPABILITY_BITS.map((k) => `capabilities.${k}`),
  "capabilities_bitmask",
  "probe.has_probe",
  "leds.count",
  "sensors.filament",
  "tools.is_multi_tool",
  "extruders.count",
  "ams",
  "extruders.has_heater_bed",
];

const hardwareCapabilitiesBitmask: Reader = reads(CAPABILITY_PATHS, (e) => {
  const caps = section(e.capabilities);
  let mask = Number(e.capabilities_bitmask ?? 0);
  if (typeof caps === "object" && caps !== null && Object.keys(caps).length > 0) {
    const probe = section(e.probe);
    const leds = section(e.leds);
    const sensors = section(e.sensors);
    const tools = section(e.tools);
    const extruders = section(e.extruders);
    mask = 0;
    for (let i = 0; i < CAPABILITY_BITS.length; i++) {
      if (caps[CAPABILITY_BITS[i]]) mask |= 1 << i;
    }
    if (probe.has_probe) mask |= 1 << 7;
    if (Number(leds.count ?? 0) > 0) mask |= 1 << 8;
    if (Number(sensors.filament ?? 0) > 0) mask |= 1 << 9;
    if (tools.is_multi_tool || Number(extruders.count ?? 0) > 1) mask |= 1 << 10;
    if (e.ams) mask |= 1 << 11;
    if (extruders.has_heater_bed) mask |= 1 << 12;
  }
  return mask;
});

// The first seven features get their own double; the rest share a bitmask.
const FEATURE_DOUBLES = [
  "macros",
  "camera",
  "bed_mesh",
  "console_gcode",
  "input_shaper",
  "filament_management",
  "manual_probe",
];

const FEATURE_BITMASK_ORDER = [
  "spoolman",
  "led_control",
  "power_devices",
  "multi_printer",
  "theme_changed",
  "timelapse",
  "favorites",
  "pid_calibration",
  "firmware_retraction",
];

const featureFlag = (name: string): Reader =>
  reads([`features.${name}`], (e) => (section(e.features)[name] ? 1 : 0));

const featureBitmask: Reader = reads(
  FEATURE_BITMASK_ORDER.map((name) => `features.${name}`),
  (e) => {
    const features = section(e.features);
    let mask = 0;
    for (let i = 0; i < FEATURE_BITMASK_ORDER.length; i++) {
      if (features[FEATURE_BITMASK_ORDER[i]]) mask |= 1 << i;
    }
    return mask;
  },
);

// Stores how many frames the backtrace has; the addresses stay in R2.
const crashBacktraceDepth: Reader = reads(
  ["backtrace_depth", "backtrace[]"],
  (e) => e.backtrace_depth ?? (Array.isArray(e.backtrace) ? e.backtrace.length : 0),
  true,
);

type ProcessRow = { name?: unknown; rss_mb?: unknown };
const processRows = (e: EventRecord): ProcessRow[] =>
  Array.isArray(e.top_processes) ? (e.top_processes as ProcessRow[]) : [];

const topProcesses: Reader = reads(["top_processes[].name", "top_processes[].rss_mb"], (e) => {
  const rows = processRows(e);
  return rows.length ? rows.map((p) => `${String(p.name ?? "")}:${Number(p.rss_mb ?? 0)}`).join(",") : undefined;
});

const topProcessRss: Reader = reads(["top_processes[].rss_mb"], (e) => {
  const rows = processRows(e);
  return rows.length ? Number(rows[0].rss_mb ?? 0) : undefined;
});

// ---------- Column constructors ----------

const column = (type: FieldType, slot: number, field: string, read?: Reader): ColumnDef =>
  read
    ? { field, type, slot, read, paths: read.paths, fallback: read.fallback }
    : { field, type, slot, paths: [field], fallback: false };

const blob = (slot: number, field: string, read?: Reader): ColumnDef => column("blob", slot, field, read);

const dbl = (slot: number, field: string, read?: Reader): ColumnDef => column("double", slot, field, read);

/**
 * Ordered so the more specific wording wins ("held below warning threshold"
 * before "below warning threshold"). The ids match the codes the client sends
 * (src/diagnostics/memory_monitor.cpp#memory_pressure_cause_code), so a client that
 * predates `reason_code` groups with one that sends it.
 */
const MEMORY_REASON_PATTERNS: readonly [RegExp, string][] = [
  [/exceeds critical threshold/i, "rss_critical"],
  [/exceeds warning threshold/i, "rss_warning"],
  [/held below warning threshold/i, "sustained_low_available"],
  [/below critical threshold/i, "available_critical"],
  [/below warning threshold/i, "available_warning"],
  [/growth .* exceeds threshold/i, "growth"],
  [/held by hysteresis/i, "hysteresis"],
  [/^no memory pressure/i, "none"],
];

/** The codes a client may send; anything else is derived from its text. */
const MEMORY_REASON_CODES: ReadonlySet<string> = new Set([
  ...MEMORY_REASON_PATTERNS.map(([, code]) => code),
]);

/**
 * A memory_warning reason as a code with no measurements in it. The client's
 * `reason_code` wins; otherwise a known wording maps to its code, and any
 * other text becomes a snake_case slug of its words with the numbers dropped.
 */
export function memoryReasonCode(reasonCode: unknown, reason: unknown): string {
  if (typeof reasonCode === "string" && MEMORY_REASON_CODES.has(reasonCode)) return reasonCode;
  const text = typeof reason === "string" ? reason : "";
  for (const [pattern, code] of MEMORY_REASON_PATTERNS) {
    if (pattern.test(text)) return code;
  }
  return text
    .replace(/[+-]?\d+(\.\d+)?/g, " ")
    .toLowerCase()
    .replace(/[^a-z]+/g, "_")
    .replace(/^_+|_+$/g, "")
    .slice(0, 64);
}

/**
 * The reason code of a memory_warning row as Analytics Engine stored it. A row written before
 * the codes were stored holds the client's text, which the same derivation reads; a stored
 * code passes through.
 */
export function storedMemoryReason(stored: unknown): string {
  const value = typeof stored === "string" ? stored : "";
  return memoryReasonCode(value, value);
}

const memoryReason: Reader = reads(["reason_code", "reason"], (e) => memoryReasonCode(e.reason_code, e.reason));

const device = blob(1, "device_id");
const versionPlatform = [
  blob(2, "app_version", appVersion),
  blob(3, "app_platform", appPlatform),
];

/** Idempotency key parts for delta point kinds: (device_id, boot_id, snapshot_seq). */
const deltaColumns = [
  blob(13, "boot_id"),
  blob(14, "app_board", appBoard),
  dbl(9, "schema_version"),
  dbl(10, "snapshot_seq"),
];

const kind = (name: string, columns: ColumnDef[]): PointKind => ({ kind: name, columns });

/** screensaver_usage's per-saver maps, each keyed by the saver's stable name. */
export const SAVER_MAPS = [
  "saver_shown_sec",
  "saver_starts",
  "saver_woke_by_touch",
  "saver_stopped_other",
  "saver_too_heavy",
] as const;

// ---------- The table ----------

const KINDS: PointKind[] = [
  kind("session", [
    device,
    blob(2, "app_version", appVersion),
    blob(3, "app_platform", appPlatform),
    blob(4, "printer_model", nested("printer", "detected_model", "printer_model")),
    blob(5, "kinematics", nested("printer", "kinematics", "kinematics")),
    blob(6, "display", nested("app", "display", "display")),
    blob(7, "locale", nested("app", "locale", "locale")),
    blob(8, "theme", nested("app", "theme", "theme")),
    blob(9, "arch", nested("host", "arch", "arch")),
    blob(10, "zip_tool", nested("app", "zip_tool", "zip_tool")),
    // Resolved printer board; splits the unified "mips" platform key.
    blob(11, "app_board", appBoard),
    blob(13, "install_source", allowlisted(nested("app", "install_source"), INSTALL_SOURCES)),
    blob(14, "host_mod", hostMod),
    // The 3D G-code preview's inputs, so a software-GL draw stall can be told
    // from other hangs. gl_renderer is this launch's (absent until a GL context has existed), or
    // the previous launch's when app.gl_identity_prior_run is set.
    blob(15, "gl_renderer", nested("app", "gl_renderer")),
    blob(16, "gl_software", triState(nested("app", "gl_software"))),
    blob(17, "gcode_render_mode", allowlisted(nested("app", "gcode_render_mode"), GCODE_RENDER_MODES)),
    blob(18, "gpu_3d_blocked", triState(nested("app", "gpu_3d_blocked"))),
    dbl(1, "ram_total_mb", nested("host", "ram_total_mb", "ram_total_mb")),
    dbl(2, "cpu_cores", nested("host", "cpu_cores", "cpu_cores")),
    dbl(3, "extruder_count", nested("printer", "extruder_count", "extruder_count")),
  ]),

  kind("print_outcome", [
    device,
    blob(2, "outcome"),
    blob(3, "filament_type"),
    blob(4, "app_version", appVersion),
    blob(13, "app_platform", appPlatform),
    blob(14, "app_board", appBoard),
    dbl(1, "duration_sec"),
    dbl(2, "nozzle_temp"),
    dbl(3, "bed_temp"),
    dbl(4, "filament_used_mm"),
    dbl(5, "phases_completed"),
    // Why and where it ended (#2166); empty on clients too old to say.
    blob(15, "cancel_origin", allowlisted(flat("cancel_origin"), CANCEL_ORIGINS)),
    blob(16, "failure_class", allowlisted(flat("failure_class"), FAILURE_CLASSES)),
    // 0 percent is a real reading, so stored + 1 (0 = absent).
    dbl(9, "progress_pct", plusOne("progress_pct")),
    // A cancel on the first layer: 2 yes, 1 no, 0 not a cancel or no layer info.
    dbl(10, "cancelled_first_layer", yesNoPlusOne("cancelled_first_layer")),
    // Days since the last run, capped at 31 (31 also means never); stored + 1.
    dbl(11, "days_since_coach", plusOne("days_since_coach")),
    dbl(12, "days_since_pa_tower", plusOne("days_since_pa_tower")),
    dbl(13, "days_since_calibration", plusOne("days_since_calibration")),
  ]),

  // One point per load, unload or tool change (#2167).
  kind("filament_op", [
    device,
    ...versionPlatform,
    blob(4, "backend", allowlisted(flat("backend"), AMS_TYPE_SLUGS)),
    blob(5, "op", allowlisted(flat("op"), FILAMENT_OPS)),
    blob(6, "outcome", allowlisted(flat("outcome"), FILAMENT_OP_OUTCOMES)),
    blob(7, "error_class", allowlisted(flat("error_class"), FILAMENT_OP_ERRORS)),
    blob(8, "duration_bucket", allowlisted(flat("duration_bucket"), SHORT_DURATION_BUCKETS)),
    blob(13, "app_board", appBoard),
    dbl(1, "during_print"),
    // Operations this row counts: pooled successes and repeated failures arrive as one row.
    dbl(2, "count"),
  ]),

  // One point per guided calibration step that ran (#2168).
  kind("calibration_outcome", [
    device,
    ...versionPlatform,
    blob(4, "type", allowlisted(flat("type"), CALIBRATION_TYPES)),
    blob(5, "outcome", allowlisted(flat("outcome"), CALIBRATION_OUTCOMES)),
    blob(6, "failure_class", allowlisted(flat("failure_class"), FAILURE_CLASSES)),
    blob(7, "duration_bucket", allowlisted(flat("duration_bucket"), SHORT_DURATION_BUCKETS)),
    blob(13, "app_board", appBoard),
  ]),

  // One point per full setup wizard run, sent once the user has opted in.
  kind("wizard_run", [
    device,
    ...versionPlatform,
    blob(4, "furthest_step", allowlisted(flat("furthest_step"), WIZARD_STEPS)),
    // Empty for a finished run.
    blob(5, "abandoned_step", allowlisted(flat("abandoned_step"), WIZARD_STEPS)),
    blob(13, "app_board", appBoard),
    dbl(1, "duration_sec"),
    dbl(2, "completed"),
    dbl(3, "attempt"),
  ]),

  // Written by the worker itself (src/flood_cap.ts), never by a client event: one device's
  // error events dropped over the daily cap, as the day's tally is purged.
  kind("error_flood", [
    device,
    blob(2, "day"),
    dbl(1, "dropped"),
  ]),

  kind("crash", [
    device,
    blob(2, "app_version", appVersion),
    blob(3, "signal_name"),
    blob(4, "app_platform", appPlatform),
    blob(5, "load_base"),
    blob(6, "fault_code_name"),
    blob(7, "fault_addr"),
    blob(8, "app_board", appBoard),
    // The first in-binary backtrace frame's offset from load_base; "" when none.
    blob(9, "crash_frame", shaped(flat("crash_frame"), CRASH_FRAME_SHAPE)),
    dbl(1, "uptime_sec"),
    dbl(2, "signal", firstOf(flat("signal"), flat("signal_number"))),
    dbl(3, "backtrace_depth", crashBacktraceDepth),
  ]),

  // blob2 is the version the device was RUNNING, which the version filter and
  // per-version release stats read; the release it tried to move to is blob5.
  kind("update_failed", [
    device,
    blob(2, "from_version", fromVersion),
    blob(3, "app_platform", appPlatform),
    blob(4, "reason"),
    blob(5, "version", targetVersion),
    dbl(1, "http_code"),
    dbl(2, "file_size"),
    dbl(3, "exit_code"),
    // Why a download or install failed (#1813). Older clients send none of
    // these, so they read as empty / 0.
    blob(6, "transfer_error"),
    blob(7, "host"),
    blob(8, "install_detail"),
    dbl(4, "transfer_code"),
  ]),

  // blob2 is the release the device is running now; blob4 is where it came from.
  kind("update_success", [
    device,
    blob(2, "version", targetVersion),
    blob(3, "app_platform", appPlatform),
    blob(4, "from_version", fromVersion),
  ]),

  kind("memory_snapshot", [
    device,
    ...versionPlatform,
    blob(4, "trigger"),
    dbl(1, "uptime_sec"),
    dbl(2, "rss_kb"),
    dbl(3, "vm_size_kb"),
    dbl(4, "vm_peak_kb"),
    dbl(5, "vm_hwm_kb"),
    // Host memory the whole system had free; stored + 1 (0 = absent) because 0 MB is a real reading.
    // Older hang events carry no memory of their own, so the loop reads this series to tell
    // a host out of memory from an app that blocked.
    dbl(6, "system_available_mb", plusOne("system_available_mb")),
    // What the printer was doing: the client's PrintJobState int (0 standby .. 5 error), stored + 1
    // (0 = absent: a client too old to send it, or -1 unset) so a query keeps 0 as a real state.
    dbl(7, "print_state", plusOne("print_state")),
  ]),

  kind("memory_warning", [
    device,
    ...versionPlatform,
    blob(4, "level"),
    // A code, not the client's text: the text carries the measurements, which have their own columns.
    blob(5, "reason", memoryReason),
    dbl(1, "uptime_sec"),
    dbl(2, "rss_kb"),
    dbl(3, "vm_size_kb"),
    dbl(4, "system_available_mb"),
    dbl(5, "growth_5min_kb"),
    dbl(6, "private_dirty_kb"),
    dbl(7, "pss_kb"),
    dbl(8, "system_total_mb"),
    // Who holds the memory, at warning and critical: "name:MB" joined by commas, largest first.
    blob(13, "top_processes", topProcesses),
    dbl(9, "top_process_rss_mb", topProcessRss),
  ]),

  kind("hardware_profile", [
    device,
    ...versionPlatform,
    blob(4, "printer_model", nested("printer", "detected_model", "printer_model")),
    blob(5, "kinematics", nested("printer", "kinematics", "kinematics")),
    blob(6, "mcu_chip", nested("mcus", "primary", "mcu_chip")),
    // No current client sends probe.type; kept so stored rows stay readable.
    blob(7, "probe_type", nested("probe", "type", "probe_type")),
    blob(8, "ams_type", nested("ams", "type")),
    // Tri-state strings: a bitmask bit cannot tell false from "client too old".
    blob(9, "has_helix_macros", triState(nested("macros", "has_helix_macros"))),
    blob(10, "moonraker_is_local", triState(flat("moonraker_is_local"))),
    blob(13, "app_board", appBoard),
    dbl(
      1,
      "extruder_count",
      firstOf(
        nested("extruders", "count"),
        nested("printer", "extruder_count", "extruder_count"),
      ),
    ),
    dbl(2, "fan_count", firstOf(nested("fans", "total"), nested("fans", "count", "fan_count"))),
    dbl(3, "sensor_count", hardwareSensorCount),
    dbl(4, "macro_count", firstOf(nested("macros", "total_count"), nested("macros", "count", "macro_count"))),
    dbl(5, "build_vol_x", nested("build_volume", "x_mm", "build_vol_x")),
    dbl(6, "build_vol_y", nested("build_volume", "y_mm", "build_vol_y")),
    dbl(7, "build_vol_z", nested("build_volume", "z_mm", "build_vol_z")),
    dbl(8, "capabilities_bitmask", hardwareCapabilitiesBitmask),
  ]),

  kind("settings_snapshot", [
    device,
    ...versionPlatform,
    blob(4, "theme_name", themeName),
    blob(5, "locale", nested("app", "locale", "locale")),
    blob(6, "auto_update_channel"),
    blob(7, "time_format"),
    blob(8, "theme", darkLightTheme),
    dbl(1, "brightness_pct"),
    dbl(2, "screensaver_timeout_sec"),
    dbl(3, "screen_blank_timeout_sec"),
    dbl(4, "sound_enabled"),
    dbl(5, "animations_enabled"),
    // Adoption flags no overlay or widget visit can show; "" is a client too old to send them.
    blob(13, "spoolman_configured", triState(flat("spoolman_configured"))),
    blob(14, "theme_changed", triState(flat("theme_changed"))),
    blob(15, "multi_printer", triState(flat("multi_printer"))),
    // The configured saver's stable registry name, "off" for none; "" is a client too old to send it.
    blob(16, "screensaver_type"),
  ]),

  // One point per distinct home widget id; `count` is how many times it is placed.
  kind("widget_placement", [
    device,
    ...versionPlatform,
    blob(4, "widget_id", shaped(fromItem("widget_id", "home_widgets[]"), ID_SHAPE)),
    dbl(1, "count", fromItem("count", "home_widgets[]")),
  ]),

  // One point per panel in the event's panel maps.
  kind("panel_usage", [
    device,
    ...versionPlatform,
    blob(
      4,
      "panel_name",
      shaped(fromItem("panel_name", "panel_time_sec.*", "panel_visits.*", "panel_active_sec.*", "panel_name"), ID_SHAPE),
    ),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "time_sec", fromItem("time_sec", "panel_time_sec.*", "time_sec")),
    dbl(3, "visits", fromItem("visits", "panel_visits.*", "visits")),
    dbl(4, "overlay_open_count"),
    // Seconds the panel showed with nothing on top and the display awake.
    dbl(11, "active_sec", fromItem("active_sec", "panel_active_sec.*")),
    // The window's idle seconds (dimmed, asleep, screensaver): one value per event, on every row.
    dbl(12, "screen_idle_sec"),
    // The window's short taps on the screen, for a touch-miss rate: one value per event, on every row.
    dbl(13, "tap_count"),
  ]),

  kind("widget_interaction", [
    device,
    ...versionPlatform,
    blob(4, "widget_id", shaped(fromItem("widget_id", "widget_interactions.*"), ID_SHAPE)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "count", fromItem("count", "widget_interactions.*")),
  ]),

  kind("overlay_visit", [
    device,
    ...versionPlatform,
    blob(4, "overlay_name", shaped(fromItem("overlay_name", "overlay_visits.*", "overlay_time_sec.*", "overlay_bounces.*"), ID_SHAPE)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "count", fromItem("count", "overlay_visits.*")),
    // Seconds the overlay was on top with the display awake.
    dbl(11, "time_sec", fromItem("time_sec", "overlay_time_sec.*")),
    // Closes the user made (back button or backdrop) within 3 s of the open.
    dbl(12, "bounces", fromItem("bounces", "overlay_bounces.*")),
  ]),

  // One point per modal dialog opened in the window.
  kind("modal_open", [
    device,
    ...versionPlatform,
    blob(4, "modal_name", shaped(fromItem("modal_name", "modal_opens.*", "modal_bounces.*"), ID_SHAPE)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "count", fromItem("count", "modal_opens.*")),
    // Backdrop taps or ESC within 3 s of the open.
    dbl(11, "bounces", fromItem("bounces", "modal_bounces.*")),
  ]),

  // One point per greyed-out control tapped in the window, keyed "<screen>:<control>".
  kind("disabled_tap", [
    device,
    ...versionPlatform,
    blob(4, "screen", shaped(fromItem("screen", "disabled_taps.*"), ID_SHAPE)),
    blob(5, "control", shaped(fromItem("control", "disabled_taps.*"), ID_SHAPE)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "count", fromItem("count", "disabled_taps.*")),
  ]),

  // One point per screen size, scale and miss distance with taps on nothing tappable.
  kind("touch_miss", [
    device,
    ...versionPlatform,
    blob(4, "breakpoint", allowlisted(fromItem("breakpoint", "touch_misses.*"), UI_BREAKPOINTS)),
    blob(5, "ui_scale", shaped(fromItem("ui_scale", "touch_misses.*"), /^(auto|[0-9]{1,3})$/)),
    blob(6, "distance_bucket", allowlisted(fromItem("distance_bucket", "touch_misses.*"), MISS_BUCKETS)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "count", fromItem("count", "touch_misses.*")),
  ]),

  // One point per alert from the fixed list seen in the window, with what closed it.
  kind("alert_outcome", [
    device,
    ...versionPlatform,
    blob(4, "alert_id", allowlisted(fromItem("alert_id", "alert_outcomes.*"), ALERT_IDS)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "shown", fromItem("shown", "alert_outcomes.*")),
    // The primary or action button: went ahead with what the alert offered.
    dbl(3, "acted", fromItem("acted", "alert_outcomes.*")),
    // The cancel button.
    dbl(4, "declined", fromItem("declined", "alert_outcomes.*")),
    // Backdrop tap or ESC.
    dbl(5, "dismissed", fromItem("dismissed", "alert_outcomes.*")),
  ]),

  // One point per webcam service a camera view streamed from in the window.
  kind("camera_stream", [
    device,
    ...versionPlatform,
    blob(4, "service", allowlisted(fromItem("service", "camera_streams.*"), CAMERA_SERVICES)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "starts", fromItem("starts", "camera_streams.*")),
    // No first frame within 10 s, or an error before one.
    dbl(3, "start_failures", fromItem("start_failures", "camera_streams.*")),
    // Sessions by frame rate reached; a session under 2 s past its first frame has none.
    dbl(4, "fps_lt1", fromItem("fps_lt1", "camera_streams.*")),
    dbl(5, "fps_1_5", fromItem("fps_1_5", "camera_streams.*")),
    dbl(6, "fps_5_10", fromItem("fps_5_10", "camera_streams.*")),
    dbl(7, "fps_10_20", fromItem("fps_10_20", "camera_streams.*")),
    dbl(8, "fps_20_plus", fromItem("fps_20_plus", "camera_streams.*")),
    dbl(11, "fallback_sec", fromItem("fallback_sec", "camera_streams.*")),
  ]),

  // One point per feature action used in the window; the key comes from a fixed list.
  kind("feature_action", [
    device,
    ...versionPlatform,
    blob(4, "action", allowlisted(fromItem("action", "feature_actions.*"), USAGE_ACTIONS)),
    ...deltaColumns,
    blob(15, "printer_model", usagePrinterModel),
    dbl(1, "session_duration_sec"),
    dbl(2, "count", fromItem("count", "feature_actions.*")),
    // Whole days from the device's first telemetry day to this key's first use,
    // sent once per device; 0 when this window holds no first use.
    dbl(11, "first_use_days", itemPlusOne("first_use_days", "feature_first_use_days.*")),
  ]),

  // One point per saver in the event's saver maps.
  kind("screensaver_usage", [
    device,
    ...versionPlatform,
    blob(4, "saver_name", fromItem("saver_name", ...SAVER_MAPS.map((m) => `${m}.*`))),
    ...deltaColumns,
    dbl(1, "shown_sec", fromItem("shown_sec", "saver_shown_sec.*")),
    dbl(2, "starts", fromItem("starts", "saver_starts.*")),
    dbl(3, "woke_by_touch", fromItem("woke_by_touch", "saver_woke_by_touch.*")),
    dbl(4, "stopped_other", fromItem("stopped_other", "saver_stopped_other.*")),
    dbl(5, "too_heavy", fromItem("too_heavy", "saver_too_heavy.*")),
  ]),

  // One point per (saver, gate level) a run ended at; `runs` is how many did.
  kind("screensaver_level", [
    device,
    ...versionPlatform,
    blob(4, "saver_name", fromItem("saver_name", "saver_settled_levels.*")),
    ...deltaColumns,
    dbl(1, "level", fromItem("level", "saver_settled_levels.*")),
    dbl(2, "runs", fromItem("runs", "saver_settled_levels.*")),
  ]),

  kind("connection_stability", [
    device,
    ...versionPlatform,
    blob(13, "boot_id"),
    blob(14, "app_board", appBoard),
    dbl(1, "session_duration_sec"),
    dbl(2, "connect_count"),
    dbl(3, "disconnect_count"),
    dbl(4, "total_connected_sec"),
    dbl(5, "total_disconnected_sec"),
    dbl(6, "longest_disconnect_sec"),
    dbl(7, "klippy_error_count"),
    dbl(8, "klippy_shutdown_count"),
    dbl(9, "schema_version"),
    dbl(10, "snapshot_seq"),
  ]),

  kind("print_start_context", [
    device,
    ...versionPlatform,
    blob(4, "slicer"),
    blob(5, "file_size_bucket"),
    blob(6, "estimated_duration_bucket"),
    blob(7, "source"),
    blob(13, "app_board", appBoard),
    dbl(1, "tool_count_used"),
    dbl(2, "has_thumbnail"),
    dbl(3, "ams_active"),
  ]),

  kind("error_encountered", [
    device,
    ...versionPlatform,
    blob(4, "category"),
    blob(5, "code"),
    blob(6, "context"),
    blob(13, "app_board", appBoard),
    // A main_loop_hang names the screen and the GL renderer; other errors leave these empty.
    blob(14, "gl_renderer"),
    blob(15, "gl_software", triState(flat("gl_software"))),
    blob(16, "active_overlay"),
    blob(17, "pressure_level"),
    // A main_loop_hang names the main thread's scheduler state (one letter) and wait channel;
    // other errors, and builds that send neither, leave these empty.
    blob(18, "main_state"),
    blob(19, "main_wchan"),
    dbl(1, "uptime_sec"),
    // A main_loop_hang's doubles, each stored + 1 (0 = absent): panel 0 is
    // Home, and 0 MB available or 0 major faults are real readings.
    dbl(9, "active_panel", plusOne("active_panel")),
    dbl(10, "mem_available_mb", plusOne("mem_available_mb")),
    dbl(11, "major_faults", plusOne("major_faults")),
  ]),

  kind("performance_snapshot", [
    device,
    ...versionPlatform,
    blob(4, "worst_panel"),
    dbl(1, "snapshot_seq"),
    dbl(2, "frame_time_p50_ms"),
    dbl(3, "frame_time_p95_ms"),
    dbl(4, "frame_time_p99_ms"),
    dbl(5, "dropped_frame_count"),
    dbl(6, "total_frame_count"),
    dbl(7, "worst_panel_p95_ms"),
    // No current client sends it; kept so stored rows stay readable.
    dbl(8, "task_handler_max_ms"),
    // The renderer the session event usually misses: it is learned at the first 3D preview.
    blob(13, "gl_renderer"),
    blob(14, "gl_software", triState(flat("gl_software"))),
  ]),

  kind("feature_adoption", [
    device,
    ...versionPlatform,
    ...FEATURE_DOUBLES.map((name, i) => dbl(i + 1, name, featureFlag(name))),
    dbl(8, "feature_bitmask", featureBitmask),
  ]),

  // One point per changed setting; `change_count` is 1 per change and 0 for an
  // event that lists none.
  kind("settings_change", [
    device,
    ...versionPlatform,
    blob(4, "setting", fromItem("setting", "changes[].setting")),
    blob(5, "old_value", fromItem("old_value", "changes[].old_value")),
    blob(6, "new_value", fromItem("new_value", "changes[].new_value")),
    dbl(
      1,
      "change_count",
      reads(["changes[].setting", "changes[].old_value", "changes[].new_value"], (_e, item) => (item ? 1 : 0)),
    ),
  ]),

  // Window totals; the per-tag breakdown is R2-only.
  kind("async_lifetime_skips", [
    device,
    ...versionPlatform,
    dbl(1, "uptime_sec"),
    dbl(2, "total_skips"),
    dbl(3, "other_count"),
    dbl(4, "is_shutdown"),
  ]),

  // Written by the daily cron (cdn_fleet.ts snapshotToDataPoints), never by a
  // device event, so no event fans out to it. Slot 1 is the UTC day described,
  // not a device_id.
  kind("cdn_fleet_daily", [
    blob(1, "date"),
    blob(2, "channel"),
    blob(3, "truncated"),
    dbl(1, "polls"),
    dbl(2, "sources"),
    dbl(3, "countries"),
    dbl(4, "errors"),
  ]),
];

export const POINT_KINDS: Record<string, PointKind> = Object.fromEntries(
  KINDS.map((k) => [k.kind, k]),
);

/** Event type -> the point kinds it writes, in write order. */
export const EVENT_FANOUT: Record<string, string[]> = {
  session: ["session"],
  print_outcome: ["print_outcome"],
  crash: ["crash"],
  update_failed: ["update_failed"],
  update_success: ["update_success"],
  memory_snapshot: ["memory_snapshot"],
  memory_warning: ["memory_warning"],
  hardware_profile: ["hardware_profile"],
  settings_snapshot: ["settings_snapshot", "widget_placement"],
  panel_usage: [
    "panel_usage",
    "widget_interaction",
    "overlay_visit",
    "modal_open",
    "feature_action",
    "disabled_tap",
    "touch_miss",
    "alert_outcome",
    "camera_stream",
  ],
  connection_stability: ["connection_stability"],
  screensaver_usage: ["screensaver_usage", "screensaver_level"],
  print_start_context: ["print_start_context"],
  error_encountered: ["error_encountered"],
  performance_snapshot: ["performance_snapshot"],
  feature_adoption: ["feature_adoption"],
  settings_changes: ["settings_change"],
  async_lifetime_skips: ["async_lifetime_skips"],
  filament_op: ["filament_op"],
  calibration_outcome: ["calibration_outcome"],
  wizard_run: ["wizard_run"],
};

function mergeLists(...groups: Array<Record<string, string[]>>): Record<string, string[]> {
  const out: Record<string, string[]> = {};
  for (const group of groups) {
    for (const [event, paths] of Object.entries(group)) (out[event] ??= []).push(...paths);
  }
  return out;
}

/**
 * Event type -> client fields deliberately kept out of Analytics Engine, in
 * ColumnDef.paths notation. An entry keeps its whole subtree: R2 still holds
 * the raw event. Every field the client sends is either read by a column of
 * the event's kinds or listed here (src/__tests__/contract.test.ts).
 */
export const R2_ONLY: Record<string, string[]> = mergeLists(
  // AE write time is the time axis, so the client's clock is never a column.
  Object.fromEntries(Object.keys(EVENT_FANOUT).map((event) => [event, ["timestamp"]])),
  // Envelope fields a kind has no column for. boot_id and schema_version are
  // columns on the delta kinds only, where they key and gate the deltas.
  {
    session: ["boot_id", "schema_version"],
    print_outcome: ["boot_id", "schema_version"],
    crash: ["boot_id", "schema_version"],
    update_failed: ["boot_id", "schema_version", "app_board"],
    update_success: ["boot_id", "schema_version", "app_board"],
    memory_snapshot: ["boot_id", "schema_version", "app_board"],
    memory_warning: ["boot_id", "schema_version", "app_board"],
    hardware_profile: ["boot_id", "schema_version"],
    settings_snapshot: ["boot_id", "schema_version", "app_board"],
    print_start_context: ["boot_id", "schema_version"],
    error_encountered: ["boot_id", "schema_version"],
    performance_snapshot: ["boot_id", "schema_version", "app_board"],
    settings_changes: ["boot_id", "schema_version", "app_board"],
    async_lifetime_skips: ["boot_id", "schema_version", "app_board"],
    filament_op: ["boot_id", "schema_version"],
    calibration_outcome: ["boot_id", "schema_version"],
    wizard_run: ["boot_id", "schema_version"],
  },
  // Update events store the two versions they move between, and app_platform;
  // app_version repeats one version and `platform` names the release's target.
  { update_failed: ["app_version", "platform"], update_success: ["app_version", "platform"] },
  // The session kind reads its app section, which repeats these envelope fields.
  { session: ["app_version", "app_platform", "app_board"] },
  // Marks a snapshot taken at shutdown, which describes the sender rather than the window.
  {
    panel_usage: ["is_shutdown"],
    connection_stability: ["is_shutdown"],
    screensaver_usage: ["is_shutdown"],
    performance_snapshot: ["is_shutdown"],
  },
  // Session detail the hardware_profile kind stores in queryable form (model, MCU,
  // volume, capability bits), or that no dashboard view reads.
  {
    session: [
      "features",
      "host.cpu_model",
      "host.os",
      "host.screen_locality",
      "printer.build_volume",
      "printer.has_chamber",
      "printer.has_heated_bed",
      "printer.klipper_version",
      "printer.moonraker_version",
      "printer.mcu",
      "printer.mcu_count",
    ],
  },
  // Display hardware no view charts; the session kind stores the resolution.
  {
    session: ["app.display_backend", "app.input_type", "app.has_backlight", "app.has_hw_blank"],
    hardware_profile: ["display_backend"],
  },
  // Name-level hardware lists, read from R2 for printer-detection analysis.
  {
    hardware_profile: [
      "printer_objects",
      "mcus.chips",
      "fans.names",
      "leds.names",
      "macros.names",
      "sensors.filament_names",
      "sensors.temperature_names",
      "steppers.names",
    ],
  },
  // What detection says now beside who set the saved type, read from R2 to find
  // printers the database names wrongly.
  { hardware_profile: ["detection"] },
  // Hardware detail beyond the counts and capability bits the Hardware view charts.
  {
    hardware_profile: [
      "mcus.count",
      "extruders.has_chamber_heater",
      "fans.part_cooling",
      "fans.heater_fan",
      "fans.controller_fan",
      "fans.generic",
      "steppers.count",
      "leds.has_led_effects",
      "sensors.load_cell",
      "probe.has_bed_mesh",
      "probe.has_qgl",
      "probe.has_z_tilt",
      "probe.has_screws_tilt",
      "ams.unit_count",
      "ams.total_slots",
      "tools.count",
      "macros.has_print_start",
      "macros.has_nozzle_clean",
      "macros.has_heat_soak",
      "macros.has_purge_line",
      "macros.led_macro_count",
      "plugins.helix_plugin_installed",
    ],
  },
  // Hardware identity for GPU and board cohorts, queried from R2: the board and SoC from the
  // device tree, the GPU kernel driver, and the GL driver tag, version and denylist verdict.
  {
    session: [
      "host.board_model",
      "host.soc",
      "host.gpu_driver",
      "app.gl_driver",
      "app.gl_version",
      "app.gpu_denylisted",
      "app.gl_identity_prior_run",
    ],
    error_encountered: ["gl_driver", "gl_version", "gpu_denylisted"],
    performance_snapshot: ["gl_driver", "gl_version", "gpu_denylisted"],
  },
  // Process memory breakdown for one-off investigations; the kinds store the RSS and VM series.
  {
    memory_snapshot: [
      "vm_data_kb",
      "vm_swap_kb",
      "private_dirty_kb",
      "private_clean_kb",
      "shared_clean_kb",
      "pss_kb",
      "system_total_mb",
      "malloc_arena_kb",
      "malloc_uordblks_kb",
      "malloc_fordblks_kb",
      "malloc_hblks",
      "malloc_hblkhd_kb",
      // Candidate leak causes for #2215: link, Klipper and display state, fds, threads.
      "conn_state",
      "conn_state_sec",
      "klippy_state",
      "display_sleep",
      "display_sleep_sec",
      "fd_count",
      "thread_count",
      // What held the screen up and what the UI was running, for #2215.
      "top_overlay",
      "top_modal",
      "lv_timer_count",
      "lv_anim_count",
      "frames_rendered",
      "screensaver_active",
      "awake_hold",
      "job_holds_machine",
      "awake_holds_lapsed",
      "gcode_renderer_loaded",
      "gcode_viewer_render_mode",
      "gcode_watchdog_kicks",
    ],
    memory_warning: [
      "vm_hwm_kb",
      "vm_swap_kb",
      "private_clean_kb",
      "shared_clean_kb",
      "shared_dirty_kb",
      "swap_pss_kb",
      "print_state",
      "active_panel",
      "gcode_renderer_loaded",
    ],
  },
  // Crash forensics for symbolizing one crash; AE keeps the fields crashes are grouped and counted by.
  {
    crash: [
      "backtrace",
      "memory_map",
      "fault_code",
      "reg_pc",
      "reg_sp",
      "reg_lr",
      "reg_bp",
      "extra_registers",
    ],
  },
  // Per-panel frame breakdown; the kind stores the worst panel and its p95.
  { performance_snapshot: ["panels"] },
  // Per-tag skip counts; the kind stores the window totals.
  { async_lifetime_skips: ["tags"] },
);

// ---------- Lookup ----------

export function hasKind(kindName: string): boolean {
  return Object.prototype.hasOwnProperty.call(POINT_KINDS, kindName);
}

function findColumn(kindName: string, field: string): ColumnDef | undefined {
  return hasKind(kindName) ? POINT_KINDS[kindName].columns.find((c) => c.field === field) : undefined;
}

/** The Analytics Engine column name for a field: "blob7" / "double3". */
export function col(kindName: string, field: string): string {
  if (!hasKind(kindName)) throw new Error(`unknown point kind: ${kindName}`);
  const c = findColumn(kindName, field);
  if (!c) throw new Error(`point kind ${kindName} has no column ${field}`);
  return `${c.type}${c.slot}`;
}

export function hasCol(kindName: string, field: string): boolean {
  return findColumn(kindName, field) !== undefined;
}

/** One Analytics Engine row as the SQL API returns it: every slot plus timestamp and index1. */
export type RawRow = Record<string, unknown>;

/** The rows of one SQL API result; a missing or failed result has none. */
export function rowsOf<T = RawRow>(res: unknown): T[] {
  return (res as { data?: T[] } | null)?.data ?? [];
}

/** A cell read as a number; missing or non-numeric reads 0. */
export const num = (v: unknown): number => Number(v ?? 0) || 0;

/** A cell read as a string; missing reads "". */
export const str = (v: unknown): string => String(v ?? "");

/** The dashboard filters. Each one matches a schema field that differs per point kind (queries.ts). */
export const FILTER_KEYS = ["platform", "version", "model", "board"] as const;
export type FilterKey = (typeof FILTER_KEYS)[number];

/**
 * Per payload block, the active filter none of the block's point kinds carry,
 * or null. A block with one reads "not reported per <filter>": its zeros are
 * not measurements.
 */
export type NotApplicable<K extends string> = Record<K, FilterKey | null>;

/**
 * Every column of a kind read from its slot in a raw row, keyed by field name.
 * Empty strings and zero doubles are kept; a missing slot reads as "" or 0.
 */
export function decodeRow(kindName: string, row: RawRow): Record<string, string | number> {
  if (!hasKind(kindName)) throw new Error(`unknown point kind: ${kindName}`);
  const out: Record<string, string | number> = {};
  for (const c of POINT_KINDS[kindName].columns) {
    const raw = row[`${c.type}${c.slot}`];
    out[c.field] = c.type === "blob" ? String(raw ?? "") : Number(raw ?? 0) || 0;
  }
  return out;
}
