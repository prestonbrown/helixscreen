// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from "vitest";
import { mapEventToDataPoints } from "../analytics";
import {
  EVENT_FANOUT,
  MAX_SLOT,
  POINT_KINDS,
  R2_ONLY,
  col,
  hasCol,
} from "../schema";

describe("POINT_KINDS table", () => {
  it("never reuses a slot within a kind and stays inside the 20-slot limit", () => {
    for (const [name, pk] of Object.entries(POINT_KINDS)) {
      expect(pk.kind).toBe(name);
      const seen = new Set<string>();
      const fields = new Set<string>();
      for (const c of pk.columns) {
        const key = `${c.type}${c.slot}`;
        expect(seen.has(key), `${name}: ${key} used twice`).toBe(false);
        seen.add(key);
        expect(fields.has(c.field), `${name}: field ${c.field} declared twice`).toBe(false);
        fields.add(c.field);
        expect(c.slot).toBeGreaterThanOrEqual(1);
        expect(c.slot).toBeLessThanOrEqual(MAX_SLOT);
      }
    }
  });

  it("only fans out to kinds that exist", () => {
    for (const [eventType, kinds] of Object.entries(EVENT_FANOUT)) {
      expect(kinds.length, eventType).toBeGreaterThan(0);
      for (const k of kinds) expect(POINT_KINDS[k], `${eventType} -> ${k}`).toBeDefined();
    }
  });

  it("only lists R2-only fields for event types it knows", () => {
    for (const eventType of Object.keys(R2_ONLY)) {
      expect(EVENT_FANOUT[eventType], eventType).toBeDefined();
    }
  });

  // Rows already stored are read by position. A diff here means a column moved
  // or appeared: accept it only for a new field in a free slot (blobs 13-20,
  // doubles 9-20).
  it("keeps every column in its slot", () => {
    const slots = Object.entries(POINT_KINDS).flatMap(([name, pk]) =>
      (["blob", "double"] as const).map((type) => {
        const columns = pk.columns.filter((c) => c.type === type).sort((x, y) => x.slot - y.slot);
        return `${name} ${type}: ${columns.map((c) => `${col(name, c.field).slice(type.length)}=${c.field}`).join(" ")}`;
      }),
    );
    expect(slots).toMatchInlineSnapshot(`
      [
        "session blob: 1=device_id 2=app_version 3=app_platform 4=printer_model 5=kinematics 6=display 7=locale 8=theme 9=arch 10=zip_tool 11=app_board 13=install_source 14=host_mod 15=gl_renderer 16=gl_software 17=gcode_render_mode 18=gpu_3d_blocked",
        "session double: 1=ram_total_mb 2=cpu_cores 3=extruder_count",
        "print_outcome blob: 1=device_id 2=outcome 3=filament_type 4=app_version 13=app_platform 14=app_board 15=cancel_origin 16=failure_class",
        "print_outcome double: 1=duration_sec 2=nozzle_temp 3=bed_temp 4=filament_used_mm 5=phases_completed 9=progress_pct 10=cancelled_first_layer 11=days_since_coach 12=days_since_pa_tower 13=days_since_calibration",
        "filament_op blob: 1=device_id 2=app_version 3=app_platform 4=backend 5=op 6=outcome 7=error_class 8=duration_bucket 13=app_board",
        "filament_op double: 1=during_print 2=count",
        "calibration_outcome blob: 1=device_id 2=app_version 3=app_platform 4=type 5=outcome 6=failure_class 7=duration_bucket 13=app_board",
        "calibration_outcome double: ",
        "wizard_run blob: 1=device_id 2=app_version 3=app_platform 4=furthest_step 5=abandoned_step 13=app_board",
        "wizard_run double: 1=duration_sec 2=completed 3=attempt",
        "error_flood blob: 1=device_id 2=day",
        "error_flood double: 1=dropped",
        "crash blob: 1=device_id 2=app_version 3=signal_name 4=app_platform 5=load_base 6=fault_code_name 7=fault_addr 8=app_board 9=crash_frame",
        "crash double: 1=uptime_sec 2=signal 3=backtrace_depth",
        "update_failed blob: 1=device_id 2=from_version 3=app_platform 4=reason 5=version 6=transfer_error 7=host 8=install_detail",
        "update_failed double: 1=http_code 2=file_size 3=exit_code 4=transfer_code",
        "update_success blob: 1=device_id 2=version 3=app_platform 4=from_version",
        "update_success double: ",
        "memory_snapshot blob: 1=device_id 2=app_version 3=app_platform 4=trigger",
        "memory_snapshot double: 1=uptime_sec 2=rss_kb 3=vm_size_kb 4=vm_peak_kb 5=vm_hwm_kb 6=system_available_mb 7=print_state",
        "memory_warning blob: 1=device_id 2=app_version 3=app_platform 4=level 5=reason 13=top_processes",
        "memory_warning double: 1=uptime_sec 2=rss_kb 3=vm_size_kb 4=system_available_mb 5=growth_5min_kb 6=private_dirty_kb 7=pss_kb 8=system_total_mb 9=top_process_rss_mb",
        "hardware_profile blob: 1=device_id 2=app_version 3=app_platform 4=printer_model 5=kinematics 6=mcu_chip 7=probe_type 8=ams_type 9=has_helix_macros 10=moonraker_is_local 13=app_board",
        "hardware_profile double: 1=extruder_count 2=fan_count 3=sensor_count 4=macro_count 5=build_vol_x 6=build_vol_y 7=build_vol_z 8=capabilities_bitmask",
        "settings_snapshot blob: 1=device_id 2=app_version 3=app_platform 4=theme_name 5=locale 6=auto_update_channel 7=time_format 8=theme 13=spoolman_configured 14=theme_changed 15=multi_printer 16=screensaver_type",
        "settings_snapshot double: 1=brightness_pct 2=screensaver_timeout_sec 3=screen_blank_timeout_sec 4=sound_enabled 5=animations_enabled",
        "widget_placement blob: 1=device_id 2=app_version 3=app_platform 4=widget_id",
        "widget_placement double: 1=count",
        "panel_usage blob: 1=device_id 2=app_version 3=app_platform 4=panel_name 13=boot_id 14=app_board 15=printer_model",
        "panel_usage double: 1=session_duration_sec 2=time_sec 3=visits 4=overlay_open_count 9=schema_version 10=snapshot_seq 11=active_sec 12=screen_idle_sec 13=tap_count",
        "widget_interaction blob: 1=device_id 2=app_version 3=app_platform 4=widget_id 13=boot_id 14=app_board 15=printer_model",
        "widget_interaction double: 1=session_duration_sec 2=count 9=schema_version 10=snapshot_seq",
        "overlay_visit blob: 1=device_id 2=app_version 3=app_platform 4=overlay_name 13=boot_id 14=app_board 15=printer_model",
        "overlay_visit double: 1=session_duration_sec 2=count 9=schema_version 10=snapshot_seq 11=time_sec 12=bounces",
        "modal_open blob: 1=device_id 2=app_version 3=app_platform 4=modal_name 13=boot_id 14=app_board 15=printer_model",
        "modal_open double: 1=session_duration_sec 2=count 9=schema_version 10=snapshot_seq 11=bounces",
        "disabled_tap blob: 1=device_id 2=app_version 3=app_platform 4=screen 5=control 13=boot_id 14=app_board 15=printer_model",
        "disabled_tap double: 1=session_duration_sec 2=count 9=schema_version 10=snapshot_seq",
        "touch_miss blob: 1=device_id 2=app_version 3=app_platform 4=breakpoint 5=ui_scale 6=distance_bucket 13=boot_id 14=app_board 15=printer_model",
        "touch_miss double: 1=session_duration_sec 2=count 9=schema_version 10=snapshot_seq",
        "alert_outcome blob: 1=device_id 2=app_version 3=app_platform 4=alert_id 13=boot_id 14=app_board 15=printer_model",
        "alert_outcome double: 1=session_duration_sec 2=shown 3=acted 4=declined 5=dismissed 9=schema_version 10=snapshot_seq",
        "camera_stream blob: 1=device_id 2=app_version 3=app_platform 4=service 13=boot_id 14=app_board 15=printer_model",
        "camera_stream double: 1=session_duration_sec 2=starts 3=start_failures 4=fps_lt1 5=fps_1_5 6=fps_5_10 7=fps_10_20 8=fps_20_plus 9=schema_version 10=snapshot_seq 11=fallback_sec",
        "feature_action blob: 1=device_id 2=app_version 3=app_platform 4=action 13=boot_id 14=app_board 15=printer_model",
        "feature_action double: 1=session_duration_sec 2=count 9=schema_version 10=snapshot_seq 11=first_use_days",
        "screensaver_usage blob: 1=device_id 2=app_version 3=app_platform 4=saver_name 13=boot_id 14=app_board",
        "screensaver_usage double: 1=shown_sec 2=starts 3=woke_by_touch 4=stopped_other 5=too_heavy 9=schema_version 10=snapshot_seq",
        "screensaver_level blob: 1=device_id 2=app_version 3=app_platform 4=saver_name 13=boot_id 14=app_board",
        "screensaver_level double: 1=level 2=runs 9=schema_version 10=snapshot_seq",
        "connection_stability blob: 1=device_id 2=app_version 3=app_platform 13=boot_id 14=app_board",
        "connection_stability double: 1=session_duration_sec 2=connect_count 3=disconnect_count 4=total_connected_sec 5=total_disconnected_sec 6=longest_disconnect_sec 7=klippy_error_count 8=klippy_shutdown_count 9=schema_version 10=snapshot_seq",
        "print_start_context blob: 1=device_id 2=app_version 3=app_platform 4=slicer 5=file_size_bucket 6=estimated_duration_bucket 7=source 13=app_board",
        "print_start_context double: 1=tool_count_used 2=has_thumbnail 3=ams_active",
        "error_encountered blob: 1=device_id 2=app_version 3=app_platform 4=category 5=code 6=context 13=app_board 14=gl_renderer 15=gl_software 16=active_overlay 17=pressure_level 18=main_state 19=main_wchan",
        "error_encountered double: 1=uptime_sec 9=active_panel 10=mem_available_mb 11=major_faults",
        "performance_snapshot blob: 1=device_id 2=app_version 3=app_platform 4=worst_panel 13=gl_renderer 14=gl_software",
        "performance_snapshot double: 1=snapshot_seq 2=frame_time_p50_ms 3=frame_time_p95_ms 4=frame_time_p99_ms 5=dropped_frame_count 6=total_frame_count 7=worst_panel_p95_ms 8=task_handler_max_ms",
        "feature_adoption blob: 1=device_id 2=app_version 3=app_platform",
        "feature_adoption double: 1=macros 2=camera 3=bed_mesh 4=console_gcode 5=input_shaper 6=filament_management 7=manual_probe 8=feature_bitmask",
        "settings_change blob: 1=device_id 2=app_version 3=app_platform 4=setting 5=old_value 6=new_value",
        "settings_change double: 1=change_count",
        "async_lifetime_skips blob: 1=device_id 2=app_version 3=app_platform",
        "async_lifetime_skips double: 1=uptime_sec 2=total_skips 3=other_count 4=is_shutdown",
        "cdn_fleet_daily blob: 1=date 2=channel 3=truncated",
        "cdn_fleet_daily double: 1=polls 2=sources 3=countries 4=errors",
      ]
    `);
  });
});

describe("col / hasCol", () => {
  it("throws on an unknown kind or field and reports false from hasCol", () => {
    expect(() => col("nope", "x")).toThrow(/unknown point kind/);
    expect(() => col("crash", "nope")).toThrow(/no column nope/);
    expect(() => col("constructor", "x")).toThrow(/unknown point kind/);
    expect(hasCol("nope", "x")).toBe(false);
    expect(hasCol("crash", "nope")).toBe(false);
    expect(hasCol("constructor", "x")).toBe(false);
  });
});

describe("table-driven writer", () => {
  it("takes an update's target from version, never from app_version", () => {
    // [event, its version, the slot the target is in, the slot from_version is in]
    const table: [string, string | undefined, number, number][] = [
      ["update_failed", "1.0.5", Number(col("update_failed", "version").slice(4)) - 1, Number(col("update_failed", "from_version").slice(4)) - 1],
      ["update_failed", undefined, 4, Number(col("update_failed", "from_version").slice(4)) - 1],
      ["update_success", "1.0.5", 1, 3],
    ];
    for (const [event, version, target, from] of table) {
      const [dp] = mapEventToDataPoints({ event, device_id: "d", version, app_version: "1.0.4", from_version: "1.0.3" });
      expect([dp.blobs![target], dp.blobs![from]], `${event} ${version}`).toEqual([version ?? "", "1.0.3"]);
      expect(dp.blobs, `${event} ${version}`).not.toContain("1.0.4");
    }
  });

  it("fans a delta event out into points that all carry its boot, sequence and schema", () => {
    const envelope = { device_id: "dev", schema_version: 3, boot_id: "boot-1", snapshot_seq: 7, app_version: "1.1.0" };
    const blob = (p: { indexes?: string[]; blobs?: string[] }, f: string) =>
      p.blobs![Number(col(p.indexes![0], f).slice(4)) - 1];
    const double = (p: { indexes?: string[]; doubles?: number[] }, f: string) =>
      p.doubles![Number(col(p.indexes![0], f).slice(6)) - 1];
    const panel = mapEventToDataPoints({
      ...envelope,
      event: "panel_usage",
      session_duration_sec: 600,
      panel_time_sec: { home: 30 },
      panel_visits: { home: 2 },
      widget_interactions: { temp: 4 },
      overlay_visits: { settings: 3 },
    });
    const saver = mapEventToDataPoints({
      ...envelope,
      event: "screensaver_usage",
      saver_shown_sec: { maze: 40, pipes: 90 },
      saver_starts: { maze: 1, pipes: 2 },
      saver_woke_by_touch: { pipes: 1 },
      saver_stopped_other: { pipes: 1 },
      saver_too_heavy: { maze: 1 },
      saver_settled_levels: { "maze:3": 1, "pipes:0": 1, "pipes:1": 1 },
    });
    const stability = mapEventToDataPoints({ ...envelope, event: "connection_stability", total_connected_sec: 100 });
    for (const p of [...panel, ...saver, ...stability]) {
      expect([blob(p, "boot_id"), double(p, "schema_version"), double(p, "snapshot_seq")], p.indexes![0]).toEqual(["boot-1", 3, 7]);
    }

    expect(panel.map((p) => [p.indexes![0], p.blobs![3], ...p.doubles!.slice(0, 2)])).toEqual([
      ["panel_usage", "home", 600, 30],
      ["widget_interaction", "temp", 600, 4],
      ["overlay_visit", "settings", 600, 3],
    ]);
    expect(panel[0].doubles!.slice(2, 4)).toEqual([2, 0]);
    expect(stability[0].doubles![3]).toBe(100);

    const fields = ["shown_sec", "starts", "woke_by_touch", "stopped_other", "too_heavy"];
    expect(saver.slice(0, 2).map((p) => [p.indexes![0], blob(p, "saver_name"), ...fields.map((f) => double(p, f))])).toEqual([
      ["screensaver_usage", "maze", 40, 1, 0, 0, 1],
      ["screensaver_usage", "pipes", 90, 2, 1, 1, 0],
    ]);
    expect(saver.slice(2).map((p) => [p.indexes![0], blob(p, "saver_name"), double(p, "level"), double(p, "runs")])).toEqual([
      ["screensaver_level", "maze", 3, 1],
      ["screensaver_level", "pipes", 0, 1],
      ["screensaver_level", "pipes", 1, 1],
    ]);
  });

  it("keeps install provenance to its allowlists and leaves older clients empty", () => {
    const blobFor = (field: string, app: Record<string, unknown>, printer = {}) => {
      const [dp] = mapEventToDataPoints({ event: "session", device_id: "d", app, printer });
      return dp.blobs![Number(col("session", field).slice(4)) - 1];
    };
    expect(blobFor("install_source", { install_source: "kiauh" })).toBe("kiauh");
    expect(blobFor("install_source", { install_source: "unknown" })).toBe("unknown");
    expect(blobFor("install_source", { install_source: "/home/alice" })).toBe("unknown");
    expect(blobFor("install_source", {})).toBe("");
    expect(blobFor("host_mod", { host_mod: "forge_x" })).toBe("forge_x");
    expect(blobFor("host_mod", { host_mod: "my printer" })).toBe("unknown");
    expect(blobFor("host_mod", {})).toBe("");
    const u1 = (klipper_version: string, host_mod?: string) => blobFor("host_mod", { platform: "snapmaker-u1", host_mod }, { klipper_version });
    expect([u1("2.1.2-paxx12-25"), u1("2.1.2-paxx12-25", "none"), u1("2.2.0-233"), u1("")]).toEqual(["paxx", "paxx", "none", ""]);
  });

  it("writes the settings adoption flags as 1, 0, or empty for a client that sends none", () => {
    const flags = ["spoolman_configured", "theme_changed", "multi_printer"];
    const at = (dp: { blobs?: string[] }, f: string) =>
      dp.blobs![Number(col("settings_snapshot", f).slice(4)) - 1];
    const [sent] = mapEventToDataPoints({
      event: "settings_snapshot",
      device_id: "d",
      spoolman_configured: true,
      theme_changed: false,
      multi_printer: true,
    });
    expect(flags.map((f) => at(sent, f))).toEqual(["1", "0", "1"]);
    const [old] = mapEventToDataPoints({ event: "settings_snapshot", device_id: "d" });
    expect(flags.map((f) => at(old, f))).toEqual(["", "", ""]);
  });

  it("writes widget placement and settings changes one point per element", () => {
    const placements = mapEventToDataPoints({
      event: "settings_snapshot",
      device_id: "d",
      home_widgets: ["temp", "fan", "temp"],
    });
    expect(placements.map((p) => p.indexes![0])).toEqual([
      "settings_snapshot",
      "widget_placement",
      "widget_placement",
    ]);
    expect(placements[1].blobs![3]).toBe("temp");
    expect(placements[1].doubles![0]).toBe(2);

    const changes = mapEventToDataPoints({
      event: "settings_changes",
      device_id: "d",
      changes: [{ setting: "brightness", old_value: "50", new_value: "80" }],
    });
    expect(changes).toHaveLength(1);
    expect(changes[0].blobs!.slice(3, 6)).toEqual(["brightness", "50", "80"]);
    expect(changes[0].doubles![0]).toBe(1);

    const none = mapEventToDataPoints({ event: "settings_changes", device_id: "d" });
    expect(none).toHaveLength(1);
    expect(none[0].doubles![0]).toBe(0);
  });

  it("falls back to the discoverability point for unknown and inherited event names", () => {
    for (const name of ["brand_new_event", "constructor", "toString"]) {
      const [dp] = mapEventToDataPoints({ event: name, device_id: "d" });
      expect(dp.indexes).toEqual([name]);
      expect(dp.blobs![1]).toBe(name);
    }
  });

  it("pads missing values to empty strings and zeros", () => {
    const [dp] = mapEventToDataPoints({ event: "crash" });
    expect(dp.blobs!.every((b) => b === "")).toBe(true);
    expect(dp.doubles!.every((d) => d === 0)).toBe(true);
  });
});
