# Bambu Lab LAN Protocol Research

Recorded 2026-12-12, while evaluating a Bambu H-series printer (the H3C) as a HelixScreen target.
No Bambu printer is supported today; this is groundwork for a native backend.

Bambu printers run no Klipper or Moonraker. Everything a client does on the LAN goes through
three services on the printer: MQTT for state and commands, implicit FTPS for files, and a camera
stream. A HelixScreen backend would speak these directly, behind `IMoonrakerAPI`.

Each fact below is labeled with where it comes from:

- **Observed**: seen on real hardware by the Shambu project (P1S, firmware `01.06.30.01`).
- **Secondhand**: collected from other projects' docs and code; not checked on hardware by anyone
  we can cite.

## Bambu Moonraker Shim ("Shambu"): evaluated, not adopted

[justinh-rahb/bambu-moonraker-shim](https://github.com/justinh-rahb/bambu-moonraker-shim), read at
`06d922d30f1443b29a56b865006a13d93cd4df59` (MIT, Python, about 5.8k lines). It is a Docker
container that impersonates Moonraker, translating requests to MQTT and FTPS, and bundles
Mainsail and Fluidd.

Why it is no base for HelixScreen on an H-series printer:

- It was developed and tested on one P1S. Its README disclaims X1, A1, P2S and H2 compatibility.
- Remote print start does not work, even on that P1S (see [Print start](#print-start-unsolved)).
- It models one extruder and no AMS objects. If the printer reports more than one external spool,
  it stops tracking the external spool. A multi-nozzle printer would show up as a single-extruder
  machine with no filament system.
- It needs a separate always-on host, has no authentication, and has partial Moonraker parity
  (status subscriptions are global rather than per client, and there are no Klipper config objects).
- Its P1S runs firmware that predates Bambu's authorization control, so it never meets the
  restriction an H-series printer on current firmware would impose.

What is worth keeping is in this document, plus its 3MF plate and preview parser
(`bambu_moonraker_shim/file_metadata.py`) as a reference for reading Bambu `.gcode.3mf` files.

## MQTT

| | |
|---|---|
| Broker | the printer, port 8883, TLS without certificate verification |
| Login | user `bblp`, password = the LAN access code shown on the printer |
| Protocol | MQTT 3.1.1 |
| Subscribe | `device/<SERIAL>/report` |
| Publish | `device/<SERIAL>/request` |

- **Observed:** subscribing to the request topic times out or disconnects. Only the report topic
  can be subscribed.
- **Observed:** a second TLS client could not connect while the shim held its session, even though
  a clean client connected once the shim stopped. **Secondhand:** P1/A1 firmware allows a single
  local MQTT client; X1 allows several. Treat a single client as possible on any model, because
  HelixScreen would compete with Bambu Studio, Handy and Home Assistant for that slot.
- **Secondhand:** on connect, request a full snapshot (`{"pushing": {"command": "pushall"}}`) and
  firmware info (`{"info": {"command": "get_version"}}`). Later reports are deltas and can be
  empty (`{"print": {}}`). Reports arrive constantly, even when idle.
- Commands carry a `sequence_id`. **Observed:** acknowledgements in the report echo it, which is
  the only way to tell whether the firmware accepted a command. A delivered MQTT publish proves
  nothing about acceptance.
- **Observed:** a missing broker PUBACK made a generic retrying publisher send `stop` twice. Never
  auto-replay a physical command (start, stop, load) on a transport timeout.

### State

- `print.gcode_state` reports the job state. **Secondhand:** it runs
  `PREPARE → RUNNING → PAUSE → RUNNING → FINISH/FAILED/IDLE` and can skip steps. **Observed:**
  `PREPARE` and `SLICING` mean a job is starting. A user-cancelled job reports `FAILED`, so
  cancel and failure can only be told apart by correlating the acknowledged `stop`.
- **Observed:** a new job's first deltas still carry the previous job's progress and layer until
  the reset arrives. Clear progress when a new job starts.
- `nozzle_temper`, `bed_temper` and the matching targets carry temperatures. Chamber temperature
  exists on X1 and H-series printers; P1 and A1 report no useful one.

### AMS (secondhand)

`print.ams.ams[]` is a list of units, each with `id`, `humidity`, `temp` and `tray[]`. A tray
carries `tray_type`, `tray_color` (RRGGBBAA), `tray_info_idx` (Bambu filament ID such as
`GFL99`), `nozzle_temp_min/max`, `remain`, `k`, `tag_uid` and `tray_uuid`. Units can leave gaps
in the index list when removed mid-print. The external spool is `vt_tray`, which becomes a list
on dual-nozzle printers (one per nozzle).

### Commands

- G-code: `{"print": {"command": "gcode_line", "param": "M106 P1 S255\n"}}`.
- **Observed heaters (P1S):** blocking `M109`, `M190` and `M191` are accepted. Non-blocking
  `M104` and `M140` were echoed and acknowledged when Panda Touch sent them, but a minimal direct
  client sending them got no acknowledgement and no target change. The difference was never found.
- **Observed:** `{"print": {"command": "stop"}}` cancels and is acknowledged. Pause and resume
  exist (`pause`, `resume`) but were not hardware-checked.
- **Observed external spool (P1S):** load is `ams_change_filament` with AMS 255 and target 254;
  unload uses target 255. Material settings are `ams_filament_setting` with AMS 255, tray 254,
  slot 0. Colors must be uppercase. After a load the printer asks "Has filament extruded?"
  (HMS `07FF8007`, retry `07FFC00A`), answered with `ams_control` `param=done` or `param=resume`.
  Dual-nozzle printers route the external spool per nozzle and need different handling
  (secondhand, from Bambuddy).

### Print start: unsolved

`project_file` starts a sliced `.gcode.3mf` from printer storage:

```json
{"print": {"command": "project_file", "sequence_id": "<n>",
  "param": "Metadata/plate_1.gcode", "url": "ftp:///cache/job.gcode.3mf",
  "project_id": "<n>", "profile_id": "<n>", "task_id": "<n>", "subtask_id": "<n>",
  "subtask_name": "job", "use_ams": true, "ams_mapping": [0, 1, -1],
  "bed_type": "auto", "bed_leveling": true, "flow_cali": true,
  "vibration_cali": true, "layer_inspect": true, "timelapse": false}}
```

- **Observed (P1S, firmware 01.06):** nothing the shim sent was acknowledged: QoS 0 and 1, with
  and without a `user_id`, zero and fresh nonzero job IDs, `ftp:///` and `file:///sdcard/` URLs,
  a named MQTT session. The same file started fine from the printer's own menu.
- **Observed:** `gcode_file` with the archive's basename or `/sdcard/` path got an explicit
  `fail` response, so that firmware at least parses the legacy command.
- `ams_mapping` is a JSON array of global tray IDs, one per filament in the file; `-1` marks an
  unused one. Newer firmware also takes `ams_mapping2` (a list of `{ams_id, slot_id}`).
- [Bambuddy](https://github.com/maziggy/bambuddy/blob/main/backend/app/services/bambu_mqtt.py)
  is the reference that reportedly starts prints; read it before trying again.

## Authorization control (secondhand)

Firmware from 2025 on (P1/X1 `01.08.05.00` and later; H-series ship with it) restricts write
commands from third-party LAN clients unless the printer is in LAN-only mode with Developer mode
on. Read-only telemetry still works. Any H-series plan has to assume the user turns on Developer
mode, which disconnects the printer from Bambu's cloud features. Confirm the exact behavior on
the target printer's firmware before building anything that sends commands.

## FTPS

| | |
|---|---|
| Server | the printer, port 990, implicit TLS (not explicit, not SFTP), passive mode |
| Login | user `bblp`, password = access code |
| Layout | `/` storage root, `/cache/`, `/timelapse/`, `/ipcam/` |

- **Secondhand:** FTPS keeps working with the printer on Bambu cloud.
- **Observed:** listing, download and upload work on the P1S. A round-trip of a 478 KB 3MF matched
  its SHA-256. Timestamps can come back missing; treat them as unknown, not as "now".
- `ftplib` speaks only explicit TLS. The shim subclasses it to wrap the socket in TLS at
  connect time and to wrap each passive data connection itself
  (`bambu_moonraker_shim/ftps_client.py`).

## Camera

- **Observed (P1-style):** TCP port 6000, TLS. The client sends an 80-byte auth packet:
  little-endian `0x40, 0x3000, 0, 0`, then the username and access code, each padded to 32 bytes.
  The printer then streams JPEG frames, each behind a 16-byte header whose first word is the
  frame length. One upstream connection should feed every viewer.
- **Secondhand:** X1 and H-series printers serve RTSPS on port 322
  (`rtsps://bblp:<code>@<ip>:322/streaming/live/1`) instead.

## Sliced files

A Bambu `.gcode.3mf` holds one G-code per plate (`Metadata/plate_<n>.gcode`), per-plate PNG
previews and `Metadata/slice_info.config`, which carries per-plate time, weight and filament
list. A single-plate export can be plate 4 of the project, so "plate 1" is not a safe default.
Pick the only sliced plate.

## References

- [OpenBambuAPI](https://github.com/Doridian/OpenBambuAPI): community protocol reference for
  MQTT, FTPS and cameras, by model.
- [Bambuddy](https://github.com/maziggy/bambuddy): the most complete open LAN client: print
  submission, AMS, HMS action catalog (`backend/app/data/hms_actions.json`), camera fan-out.
- [ha-bambulab](https://github.com/greghesp/ha-bambulab): Home Assistant integration, the best
  model and feature-detection table.
- [bambu-printer-manager MQTT reference](https://synman.github.io/bambu-printer-manager/mqtt-protocol-reference/).
- Shambu's own notes, at the commit above: `research/bambu_mqtt_research.md`,
  `research/bambu_ftps_research.md` and the hardware log `research/2026-10-26-compatibility.md`.
