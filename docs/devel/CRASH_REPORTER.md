# Crash Reporter (Developer Guide)

How the crash reporter works end-to-end: crash detection, report collection, delivery pipeline, UI modal, and the Cloudflare Worker that creates GitHub issues.

**Key files:**

| File | Purpose |
|------|---------|
| `include/system/crash_reporter.h` | CrashReporter API |
| `src/diagnostics/crash_reporter.cpp` | Core logic: parsing, formatting, sending |
| `include/ui_crash_report_modal.h` | Modal dialog class |
| `src/ui/notify/ui_crash_report_modal.cpp` | Modal UI logic and delivery flow |
| `ui_xml/crash_report_modal.xml` | Modal layout (XML) |
| `server/crash-worker/src/index.ts` | Cloudflare Worker (creates GitHub issues) |
| `tests/unit/test_crash_reporter.cpp` | Unit tests (30 cases, 72 assertions) |

---

## Architecture Overview

```
crash_handler.cpp                  CrashReporter                    CrashReportModal
(signal handler)                   (next startup)                   (LVGL modal)
      |                                  |                                |
  writes crash.txt          has_crash_report() → true            show_modal(screen)
  (async-signal-safe)       collect_report()                     attempt_delivery()
                            ├── parse crash.txt                       |
                            ├── platform info                    ┌────┴────────┐
                            ├── hardware info                    |             |
                            └── log tail                    try_auto_send  show_qr_code
                                                                |             |
                                                          POST to worker  QR with GitHub URL
                                                                |
                                                          crash.helixscreen.org
                                                                |
                                                          GitHub Issue created
```

### Relationship to TelemetryManager

CrashReporter and TelemetryManager both read crash.txt, and they meet in two places.

- **Boot, telemetry opted in:** `TelemetryManager::check_previous_crash()` reads crash.txt without deleting it and enqueues a crash event (skipped when `update_success.json` marks the expected post-update restart). CrashReporter's `consume_crash_file()` rotates the file afterwards. `check_previous_crash()` runs from `TelemetryManager::init()` whether or not telemetry is enabled: it sets `had_update_restart()` (which `Application` uses to skip the crash dialog after an update restart), and only the enqueue of the crash event is gated on the opt-in.
- **User sends a report:** `CrashReportModal::send_with_bundle()` calls `TelemetryManager::enqueue_crash_event_unconditional()` (and `try_send(true)`) after a successful `try_auto_send()` and before `consume_crash_file()`, because sending the report is consent for a lightweight crash event even when telemetry is off. It is a no-op if a crash event was already enqueued this session.

So crash reports are sent regardless of the telemetry setting, and the telemetry crash event follows either the opt-in or the user's explicit send; it is not skipped because CrashReporter ran first. Dismissing the modal enqueues nothing itself (`include/system/telemetry_manager.h#enqueue_crash_event_unconditional`).

---

## Crash File Format

Written by the signal handler `crash_handler::install()` sets up (async-signal-safe), to crash.txt in the writable config directory (`helix::writable_path("crash.txt")`). A K2 test crash wrote:

```
signal:11
name:SIGSEGV
version:1.1.0-beta.1
timestamp:1790526542
uptime:0
fault_addr:0x0
fault_code:1
fault_code_name:SEGV_MAPERR
reg_pc:0x566b24
reg_sp:0xbef9e884
reg_lr:0x566b38
load_base:0x0
text_start:0x10000
text_end:0x10ab8c0
crumb:89205964 boot 1.1.0-beta.1
bt:0x566b24
```

Key-value pairs, one per line; the register set depends on the architecture, and there is one `bt:` line per frame. Parsed by `crash_handler::read_crash_file()`.

### Registers

Every architecture writes `reg_pc` and `reg_sp`, plus `reg_lr` (ARM, aarch64), `reg_ra` (MIPS) or `reg_bp` (x86_64). The rest of the register file follows from the signal's ucontext:

| Architecture | Further `reg_*` lines |
|---|---|
| aarch64 (Linux) | `x0`-`x28`, `fp` (x29), `pstate` |
| ARM32 | `r0`-`r10`, `fp`, `ip`, `cpsr` |
| x86_64 (Linux) | `rax`, `rbx`, `rcx`, `rdx`, `rsi`, `rdi`, `r8`-`r15`, `eflags` |
| MIPS | `at`, `v0`, `v1`, `a0`-`a3`, `t0`-`t9`, `s0`-`s7`, `gp`, `fp` |

The callee-saved ones (x19-x28, r4-r10, rbx/r12-r15, s0-s7) are the ones a stack scan cannot recover: a crash where one of them holds a wrong value (#2104) is visible only here. The handler formats each line with `crash_handler::detail::format_register_line()`, which writes into a fixed buffer and allocates nothing. `crash_handler::extra_registers()` returns every register beyond pc/sp/lr/bp (and MIPS `ra`, which is the link register), ordered by letters then number; CrashReporter puts them all in the report's `extra_registers`, which the debug bundle and the user-approved crash report carry. TelemetryManager sends only `RegisterSet::CalleeSaved` (x19-x28, rbx, r12-r15, s0-s7, gp, fp) in the crash event's `extra_registers` object: argument and scratch registers can hold a piece of user data at the crash, such as part of a filename, which the privacy policy says telemetry never sends. A file from an older build simply has fewer `reg_*` lines.

### Stack overflows

A handler that runs on the faulting stack has no room when that stack is what overflowed. `install()` gives the installing (main) thread a 64 KiB alternate signal stack and registers the fatal signals with `SA_ONSTACK`, so a main-thread overflow still writes crash.txt. `sigaltstack` is per thread. A thread the app starts gets its own alternate stack from `helix::make_thread`. A thread a library starts has one only where app code running on it calls `helix::install_thread_altstack()` first, as the Moonraker client does in its open and close callbacks (libhv's loop thread) and the G-code streaming controller does in its `std::async` index thread (`src/rendering/gcode_streaming_controller.cpp#open_file_async`). An overflow on any other library thread dies with no crash file. On musl builds threads get a 1 MiB stack from the link flags ([BUILD_SYSTEM.md](BUILD_SYSTEM.md#target-specifications)), which makes that much less likely. A SIGSEGV that leaves no crash.txt on a device where `HELIX_CRASH_TEST=1` does write one points at a stack overflow on a thread without an alternate stack.

### Deaths the app cannot record

A crash signal the handler never caught gets a minimal record from `helix-watchdog` (`recorded_by:watchdog`, no backtrace). So does a SIGKILL (the OOM killer, a stop timeout, a `kill -9`) unless the watchdog was asked to stop or the app left the update-restart marker: `name:SIGKILL`, `uptime`, and `kill_*` lines holding only numbers read unprivileged when the watchdog reaps the app (MemTotal/MemAvailable, memory PSI avg10, peak RSS from `wait4`, OOM-kill counter deltas from `/proc/vmstat` and the cgroup's `memory.events`). `kill_cause` names the OOM killer only when one of those counters moved; otherwise it is `unknown`. Which OOM killer (`src/diagnostics/crash_record.cpp#oom_scope`): the kernel report's constraint decides when it was read, `oom_kill_in_cgroup` for `CONSTRAINT_MEMCG` (or a "Memory cgroup out of memory" kill line) and `oom_kill_on_system` for any other; without it, the cgroup's `oom` (limit hit) counter. The cgroup's `oom_kill` cannot decide: a machine-wide OOM's kill of the app counts there too, so every install in a non-root cgroup (a systemd service) would read as a cgroup kill. After an OOM kill the watchdog also reads the kernel log (as `dmesg` does, so it needs root or `dmesg_restrict` off) for the report that ended by killing the app, and records `kill_oom_invoker` (the task whose allocation invoked the OOM killer), `kill_oom_function` (a kworker's work function, else the first call-trace frame past the allocator), `kill_oom_order`, `kill_oom_constraint` (the `oom-kill:` line's `CONSTRAINT_*`), `kill_oom_memcg` (its `oom_memcg`, the cgroup whose limit was hit) and `kill_oom_memcg_limit_kb` (the report's `memory: usage ..., limit N kB` line), with `kill_cgroup_mem_peak_kb` (the app's own cgroup's `memory.peak`, read at the reaping wherever the app runs in a non-root cgroup on Linux 5.19 or later), cut to a plain charset so a task name cannot forge a record line (`src/diagnostics/crash_record.cpp#feed`). It also keeps that whole report as `kill_oom_report:` lines (printable ASCII, at most `kOomReportMaxLines` (400) lines plus the closing ones), so the Mem-Info, free lists and task table outlive a reboot that empties the kernel log; the debug bundle moves them out of `crash_txt` into `kill_oom_report` (prestonbrown/helixscreen#2314). Two more readings separate a full machine from free memory the failed allocation could not use: MemFree, CmaTotal, CmaFree, Shmem and AnonPages from the same `/proc/meminfo` read (`kill_mem_free_kb`, `kill_mem_cma_total_kb`, `kill_mem_cma_free_kb`, `kill_mem_shmem_kb`, `kill_mem_anon_kb`; MemAvailable counts free CMA, which an unmovable kernel allocation cannot use), and the app's GPU memory, which RSS leaves out. A dead process's fdinfo is gone, so the watchdog waits on the child through a pidfd and reads its `/dev/dri` fds' `/proc/<pid>/fdinfo` every `kGpuSampleIntervalMs` (5 s): `kill_gpu_drivers` (each `drm-driver`, or the node name where the kernel prints no DRM fdinfo stats), `kill_gpu_mem_kb` (the last sample, summed `drm-resident-*`, else `drm-total-*`, else `drm-memory-*`, once per `drm-client-id`) and `kill_gpu_mem_peak_kb` (`src/diagnostics/crash_record.cpp#read_gpu_memory`). A kernel before 5.3 has no pidfd, and its watchdog takes no samples; nor does one whose app has opened no `/dev/dri` node after a minute. A stop request is checked before every wait and after every sample (`src/diagnostics/crash_record.cpp#wait_for_child`). Every record the watchdog or the app writes carries `boot_id:` (`/proc/sys/kernel/random/boot_id`), so a bundle can tell a crash in this boot from one before a reboot. A record too large for the filesystem (ENOSPC, a file size limit) is written again without its `kill_oom_report:` lines (`src/diagnostics/crash_record.cpp#write_record_if_absent`). `read_crash_file()` reads `kill_cause`, the invoker, function and order, and every `kill_*` number and the GPU drivers into the report JSON (`CrashReporter::report_to_json`), and the worker files the kill as one (§ GitHub Issue Format). An app started without the watchdog (PAXX's own U1 package) gets no such record.

The OOM killer's kills come in bursts: the first victim rarely frees what the failing allocation needs (on a kernel without compaction, an order-3 request can fail with tens of MB free in smaller blocks). A relaunch inside the burst is the next victim, so after a kill by the machine's OOM killer the watchdog shows the recovery dialog as for any crash, then holds the relaunch until `/proc/vmstat`'s `oom_kill` has not moved for `kOomFirstQuietSec` (30 s) while the app's kill is the only one, or `kOomQuietSec` (45 s) from the latest kill once another follows, at most `kOomSettleMaxSec` (180 s) after the death, logging each further kill and why it went on (`include/watchdog_restart_policy.h#observe`). The time the dialog was up counts toward the wait, and the splash is shown for the rest on boards that have one (`src/helix_watchdog.cpp#settle_before_relaunch`). After either kind of OOM kill, the recovery dialog (`src/helix_watchdog.cpp#create_crash_dialog`) and the crash report dialog after the relaunch (`src/ui/notify/ui_crash_report_modal.cpp#show_modal`) say in words whether the machine ran out of memory or a memory cgroup's limit was reached, in place of the signal line. A kill bounded by a memory cgroup's limit (`oom_scope` is `Cgroup`) has no episode to wait out: the rest of the machine has memory (`src/diagnostics/crash_record.cpp#killed_by_system_oom`). An OOM kill counts as the app's only when the kernel log, if readable, names its pid (`kill_oom_victim_logged`); an OOM kill of another process during the run leaves `kill_cause:unknown`.

---

## Delivery Pipeline

Priority order - first success wins:

### 1. Auto-Send (CF Worker)

`CrashReporter::try_auto_send()` POSTs JSON to `crash.helixscreen.org/v1/report`. The worker validates the API key and creates a GitHub issue with `crash` + `auto-reported` labels.

```
Device → POST crash.helixscreen.org/v1/report → CF Worker → GitHub Issues API
         (X-API-Key header)                      (GitHub App)
```

Uses the shared telemetry ingest key (`INGEST_API_KEY`). Not a true secret - it's baked into the binary to prevent casual spam, not to authenticate individual devices.

### 2. QR Code Fallback

If auto-send fails (no network), `generate_github_url()` builds a pre-filled GitHub issue URL and displays it as a QR code. The user scans with their phone to file the issue.

URL format: `https://github.com/prestonbrown/helixscreen/issues/new?title=...&body=...&labels=crash,auto-reported`

Truncated to <2000 chars for QR compatibility. Requires `LV_USE_QRCODE=1` in `lv_conf.h`.

### 3. File Fallback

Always writes `~/helixscreen/crash_report.txt` (human-readable). Users can SCP this file to the developer.

---

## Startup Integration

In `application.cpp`, the crash reporter runs after XML components are registered and the screen exists, but before the wizard check:

```cpp
// Write mock crash file if --mock-crash flag set (testing only)
if (get_runtime_config()->mock_crash) {
    crash_handler::write_mock_crash_file("config/crash.txt");
}
m_crash_reporter.init("config");  // an Application member

// ... later, after init_ui() ...

if (m_crash_reporter.has_crash_report()) {
    auto report = m_crash_reporter.collect_report();
    CrashReportModal::show_owned(m_crash_reporter, report);
}
```

The modal self-deletes via `helix::ui::queue_update()` in `on_hide()` - no external ownership needed.

### Startup Order

```
Phase 1:  parse_args (--mock-crash flag parsed)
Phase 2:  crash_handler::install("config/crash.txt")
          CrashReporter::init("config")
          mock crash file written (if --mock-crash)
Phase 8:  XML components registered (crash_report_modal.xml)
Phase 10: init_ui() - screen exists
          → Crash detection + modal show (HERE)
Phase 12: Wizard check
          TelemetryManager::init() - crash.txt already consumed
```

---

## CrashReport Struct

Data collected at startup:

| Field | Source | Example |
|-------|--------|---------|
| `signal` | crash.txt | `11` |
| `signal_name` | crash.txt | `"SIGSEGV"` |
| `app_version` | crash.txt | `"0.9.16"` |
| `timestamp` | crash.txt | `"2026-02-12T22:31:58"` |
| `uptime_sec` | crash.txt | `3600` |
| `backtrace` | crash.txt | `["0x400abc", "0x400def"]` |
| `platform` | `helix::platform::current_key()` | `"pi4"` |
| `ram_total_mb` | `PlatformCapabilities::detect()` | `4096` |
| `cpu_cores` | `PlatformCapabilities::detect()` | `4` |
| `log_tail` | Pre-crash log lines (up to ~500; post-crash lines filtered out) | `"[2026-02-12 ...] ..."` |
| `printer_model` | Empty (Moonraker not connected yet) | `""` |
| `klipper_version` | Empty (Moonraker not connected yet) | `""` |
| `display_info` | Empty (populated later if needed) | `""` |

Note: `printer_model`, `klipper_version`, and `display_info` are empty at startup because Moonraker isn't connected yet. Future enhancement: populate these if connection is available.

---

## JSON Schema (Worker Payload)

`report_to_json()` produces this structure for the CF Worker:

```json
{
  "signal": 11,
  "signal_name": "SIGSEGV",
  "app_version": "0.9.16",
  "timestamp": "2026-02-12T22:31:58",
  "uptime_seconds": 3600,
  "backtrace": ["0x400abc", "0x400def", "0x401000"],
  "platform": "pi4",
  "printer_model": "",
  "klipper_version": "",
  "display_backend": "",
  "ram_mb": 4096,
  "cpu_cores": 4,
  "log_tail": ["[2026-02-12 22:31:55.123] ...", "..."]
}
```

Field naming follows the **worker's expectations** (not the C++ struct names). Key mappings:

| C++ struct field | JSON field | Note |
|-----------------|------------|------|
| `uptime_sec` | `uptime_seconds` | |
| `ram_total_mb` | `ram_mb` | |
| `display_info` | `display_backend` | |
| `cpu_cores` | `cpu_cores` | Worker formats as "N cores" |
| `log_tail` | `log_tail` | String in C++, split to array in JSON |

---

## CF Worker (`server/crash-worker/`)

### Endpoints

| Method | Path | Auth | Description |
|--------|------|------|-------------|
| GET | `/` | None | Health check |
| POST | `/v1/report` | `X-API-Key` | Submit crash report |
| POST | `/v1/debug-bundle` | `X-API-Key` | Upload a debug bundle, returns its share code |
| GET | `/v1/debug-bundle` | `X-Admin-Key` | List bundles |
| GET | `/v1/debug-bundle/:code` | `X-Admin-Key` | Retrieve a bundle |
| PUT | `/v1/debug-bundle/:code` | `X-Admin-Key` | Replace a stored bundle by its scrubbed copy; needs the `X-Bundle-Etag` that GET returned; `X-Bundle-Scrub: pending` marks the body as unscrubbed |

### Asking for a Bundle from the Console

`HELIX_DEBUG_BUNDLE`, typed in the Mainsail or Fluidd console, makes the running app send a
bundle and print the share code there. Nothing has to be installed, and it works while the UI
thread is stuck (`include/bundle_console_command.h`).

- **What it matches**: one live `notify_gcode_response` line, whole and exact: Klipper's
  `// Unknown command:"HELIX_DEBUG_BUNDLE"` (Creality's K1 wording too), the line of the optional
  `HELIX_DEBUG_BUNDLE` helper macro, or `// ECHO HELIX_DEBUG_BUNDLE=1`. Klipper upper-cases what
  was typed.
- **Only when typed**: Klipper answers a line of a print file the same way, so the worker then reads
  `server.gcode_store`, which lists what clients sent and never what a file ran
  (`src/application/bundle_console_command.cpp#was_typed`). No matching command before the answer:
  nothing is sent.
- **Klipper shut down or in error**: it answers every command it does not know with its own state
  message, so the name never arrives. `ECHO` still works there, hence `ECHO HELIX_DEBUG_BUNDLE=1`.
  With the Klipper process gone, Moonraker runs no command at all.
- **How it answers**: `RESPOND` when the printer has `[respond]`, else `ECHO HELIXSCREEN="..."`,
  which every Klipper has.
- **Threads**: the line arrives on the WebSocket thread and the work runs on an `HttpExecutor`
  worker. The UI thread gets 2 seconds to hand over its part; after that the `printer` and
  `ui_perf` sections read `{"unavailable": "screen frozen for N s"}`
  (`src/diagnostics/debug_bundle_collector.cpp#upload_from_worker`). A UI thread stuck inside a log
  write, or holding a lock the WebSocket thread needs, blocks this way in as well.
- **Limits**: one send at a time and 3 minutes between two, shared with the app's own
  dialog and Web Setup's **Send bundle**
  (`include/system/bundle_send_limiter.h`). The upload gate and the redaction are the same as for
  **Upload Debug Bundle**. Every HelixScreen connected to the printer answers.

### After a Freeze

A freeze sends nothing. The monitor thread saves `<config dir>/freeze_report.txt` ([LOGGING.md](LOGGING.md) has
its contents) and an empty `freeze_report.unasked` beside it. The next start asks once, "Your screen
froze. Send a debug bundle to help find out why?", with **Send** and **Not now**, and removes
`freeze_report.unasked` before it does (`src/ui/debug/ui_freeze_question.cpp`). It waits for
Klipper to be ready, no print, and no dialog, overlay, setup wizard or lock screen. A build that may
not upload does not ask.

### From the Command Line

`helix-screen --send-debug-bundle` is for an app that does not start. It runs before the instance
lock, config, display and LVGL, so it works beside a live, frozen or dead instance and writes nothing
(`src/application/send_bundle_cmd.cpp`). It prints the settings file and Moonraker address it uses,
then the share code or why there is none, and exits 0 or 1. The app's log comes from its log file,
syslog or the journal; `printer` and `ui_perf` say they are unavailable, and `device_id` is missing.
Over SSH the launcher's environment is not there: where the config folder is not `config/` beside
the program, set `HELIX_CONFIG_DIR`; where `HELIX_DIAGNOSTIC_UPLOADS` is set in `helixscreen.env`,
set that too. The 3-minute wait is per process and does not reach it.

Try the first two on the mock: `helix-screen ctl demo ui-hang` blocks the UI thread, with
`HELIX_BUNDLE_WORKER_URL` pointed at a listener of your own and `HELIX_DIAGNOSTIC_UPLOADS=1`.

### Credentials in Debug Bundles

The app redacts credentials before it uploads, but installed versions keep the rules they shipped
with, so the worker applies its own (`server/crash-worker/src/bundle-scrub.ts#"export function scrubBundle"`):
values of credential-named keys, FlashForge's account and serial keys included, and the credentials
in log and config text. An unquoted value in text goes to the end of its line. The user's note loses
only an unmistakable `password: x1y2z3`.

- Every upload is stored as it came with the metadata mark `scrub: "pending"`. After the response
  it is replaced by the clean copy (plain JSON, not gzip), or by its own bytes when there is nothing
  to redact, and the mark goes. The upload survives a scrub that fails or is killed at the CPU
  limit; the mark then stays, and `debug-bundle.sh --list` shows `[scrub pending]`.
- `server/crash-worker/scripts/scrub-stored.ts --pending` scrubs the marked ones from a
  workstation, and given a file of share codes, any stored bundle. Its header has the commands.
  A marked bundle that is not JSON cannot be scrubbed: it is reported as failed and stays marked.
- What a public issue loses on top (network and host names, logins, addresses, tokens) is one list for
  both sides, `server/crash-worker/src/public-scrub-rules.json`. After an edit run `make regen-scrub-rules`
  and add a row to `server/crash-worker/src/__tests__/public-scrub-cases.json`, which both suites read.
- A new credential key goes into the app's rules, `bundle-scrub.ts` and the checks in
  `scrub-stored.ts`.

### Secrets

Set via `wrangler secret put`:

| Secret | Purpose |
|--------|---------|
| `INGEST_API_KEY` | Shared with telemetry worker - validates device requests |
| `GITHUB_APP_PRIVATE_KEY` | Private key (PEM) of the GitHub App that files the issues (`GITHUB_APP_ID` is a plain var) |
| `ADMIN_API_KEY` | Reads, lists and replaces debug bundles (`X-Admin-Key`) |
| `RESEND_API_KEY` | Sends the notification email; skipped when unset |

`GITHUB_REPO` is set as a plain var in `wrangler.toml` (not a secret).

### Rate Limits

Per IP: 5 crash reports and 3 debug bundles per 60 seconds (`server/crash-worker/wrangler.toml`).

### Release-Version Gate

`INGEST_API_KEY` is compiled into every binary and the repo is public, so anything
built from source - a fork, a local build, a private branch - posts to the same
endpoint. Those reports can never be symbolicated: no `.sym` for that build exists
in R2 or on a GitHub release, and none ever will.

Two checks run before an issue is filed:

1. **Shape** - `app_version` must be semver-shaped (`isVersionShapeValid`). Failures
   get `400`. This also bounds the string that lands in the issue title.
2. **Published release** - `isKnownRelease()` asks GitHub whether tag `v<version>`
   exists. If it definitively does not, the report is accepted with `202
   {"status": "ignored"}` and logged, but no issue is created.

The tag check uses `git/matching-refs` (not a direct ref lookup) because "no such
tag" comes back as `200` + an empty array, which is distinguishable from a
permission or transport failure. Every other outcome **fails open** and files the
issue - a GitHub outage must never silently drop a real crash.

Reports from independently compiled binaries do arrive (#1240: a `v0.1.4` report
from a Pi, a value `VERSION.txt` has never held, with a 27 MB text segment that
matches no release build).

### Platform Gate

The worker also refuses a report whose `platform` is not in `KNOWN_PLATFORMS`
(`server/crash-worker/src/index.ts#"export function isKnownPlatform"`): every key `current_key()` can return,
plus retired keys (`k1`, `ad5x`) that deployed binaries still report. A new platform is
therefore two changes, the list and a **deploy**: until the worker is redeployed, that
platform's crashes are dropped. `tests/shell/test_update_platform_coverage.bats` fails when
`current_key()` names a key the list lacks.

Deploy from `server/crash-worker/` with `npm ci && npx vitest run && npx wrangler deploy`,
on a machine logged in to the Cloudflare account (`npx wrangler whoami`). Wrangler 4 needs
Node 20 or newer.

### Deduplication

Before filing, the worker looks for an open `crash`-labeled issue whose body
carries the same fingerprint (`findExistingIssue`); a hit gets an "Additional
occurrence" comment instead of a new issue. The search matches the labeled
`Fingerprint: ...` line rather than the bare key - GitHub tokenizes the query,
and a symbol-keyed fingerprint also appears in the backtrace table of every
issue whose crash merely passed through that function.

The fingerprint (`crashFingerprint`, `server/crash-worker/src/github-app.ts`) is
**resolved crash symbol + version**:

```
gcode_viewer_occluder_delete_cb/0.99.116
```

The symbol is normalized first - `+0x18` offset, GCC clone/specialization
suffixes (`[clone .lto_priv.0]`, `.isra.0`) and the C++ parameter list all come
off, since each of those moves between architectures and between builds of the
same source.

Signal and PC are deliberately **not** in the key. Both move with the
architecture: the same poisoned read is `SIGSEGV` at `0xa5a5a6ad` on ARM and
`SIGBUS` at `0x0` on MIPS (an unaligned address error traps before translation,
so nothing lands in `si_addr`), at a different PC on each. Keying on those
splits one defect across an issue per signal/PC combination (#1347, #1356,
#1357, #1361: all v0.99.116, all `gcode_viewer_occluder_delete_cb`).

Version stays in the key so a defect that survives into the next release files
fresh rather than reviving a closed issue.

When the top frame has no symbol - no map published for that build, or a fault
inside a shared library - the key falls back to the symbol-less
`SIGSEGV/0.99.116/0x2a00c8` shape.

A SIGKILL whose `kill_cause` is an OOM kill keys differently (`oomFingerprint` in
`server/crash-worker/src/oom-kill.ts`). When the app was a bystander, it is the
machine running out of memory, not a defect of a version: `OOM/<platform>/system`,
so every one on a platform comments on one issue, each comment naming its version
and the kernel's invoker and order. When the app's peak RSS was 30% of MemTotal or
more (GPU memory is shown in the issue but not counted: a scanout buffer shared by
the display and render drivers can appear in both), the app was the hog: `OOM-app/<platform>/<version>`, titled "HelixScreen used
N% of memory: ...", so a leak files as a defect of its version. Both keys end in a
word no platform key starts with, since GitHub's phrase search would otherwise let
`OOM/x86` match `OOM/x86-desktop`.

Because the key needs the symbol, backtrace resolution runs *before* the
dedup search, so a duplicate report pays for the symbol fetch and parse as well.

### GitHub Issue Format

The worker creates issues with:
- **Title**: `Crash: SIGSEGV in v0.9.16`; for an OOM kill,
  `Killed by the kernel OOM killer (invoked by kworker/0:1 in usbnet_deferred_kevent, order 3) on snapmaker-u1`,
  with **Cause**, **OOM scope** (``memory cgroup `/ext/firmware-config`, limit 65536 kB`` or `the whole
  machine`, then the app's cgroup peak when it was read, `oomScopeSummary`), **Peak RSS** (against MemTotal) and **Available after the kill**
  rows in the summary table. Each `kill_*` field is checked against the shape the watchdog writes and dropped
  when it does not fit (`oomKill`).
- **Labels**: `crash`, `auto-reported`
- **Body**: Markdown with Crash Summary table, System Info table, Backtrace code block, Log Tail (collapsed)

### Deployment

```bash
cd server/crash-worker
npm install
wrangler secret put INGEST_API_KEY   # same key as telemetry
wrangler secret put GITHUB_APP_PRIVATE_KEY
wrangler secret put ADMIN_API_KEY
wrangler secret put RESEND_API_KEY
wrangler deploy
```

Custom domain: `crash.helixscreen.org` - configured via `[[routes]]` in `wrangler.toml`. Requires AAAA DNS record (`100::`) with Cloudflare proxy enabled on the `helixscreen.org` zone.

---

## Modal UI

### XML Component

`ui_xml/crash_report_modal.xml` - extends `ui_dialog` with:
- Warning icon + "HelixScreen Crashed" title
- Crash details bound to `crash_report_details` subject
- Status text bound to `crash_report_status` subject
- QR container (hidden via `crash_report_show_qr` subject, shown when QR is needed)
- Dismiss / Send Report buttons

### Subject Bindings

| Subject | Type | Purpose |
|---------|------|---------|
| `crash_report_details` | string | Signal, version, uptime display |
| `crash_report_status` | string | Status messages ("Sending...", "Sent!", etc.) |
| `crash_report_show_qr` | int | QR container visibility (0=hidden, 1=visible) |

### Callback Registration

Follows the standard modal pattern, with static callbacks that find their instance through `Modal::from_event<T>()`:

```cpp
lv_xml_register_event_cb(nullptr, "on_crash_report_send", on_send_cb);
lv_xml_register_event_cb(nullptr, "on_crash_report_dismiss", on_dismiss_cb);
```

### Lifecycle

1. `show_modal()` → registers callbacks, inits subjects, populates crash details, calls `Modal::show()`
2. User clicks "Send Report" → `attempt_delivery()` tries auto-send → QR → file
3. User clicks "Dismiss" → `consume_crash_file()` + `hide()`
4. `on_hide()` → clears the framebuffer; `ModalStack` frees the instance when its entry goes

---

## Testing

### Running Tests

```bash
make unit-sweep                            # All unit tests
./build/bin/helix-tests "[crash_reporter]" # Just crash reporter
```

### Interactive Testing

```bash
./build/bin/helix-screen --test --mock-crash -vv
```

The `--mock-crash` flag writes a synthetic crash.txt with a fake SIGSEGV before crash detection runs. Requires `--test` mode. This lets you test the full UI flow without actually crashing.

On a device, `HELIX_CRASH_TEST=1` (not with `--test`, which installs no handler) crashes through a known call chain right after the handler is installed, which proves the handler writes crash.txt on that build. See [ENVIRONMENT_VARIABLES.md](ENVIRONMENT_VARIABLES.md#helix_crash_test).

### Test Coverage

30 test cases across 7 categories:

| Category | Tests | What's Covered |
|----------|-------|----------------|
| Detection | 3 | `has_crash_report()`, `consume_crash_file()` |
| Report Collection | 6 | Signal parsing, backtrace, platform, hardware info |
| Log Tail | 4 | Last N lines, short files, missing/empty files |
| Report Formatting | 6 | JSON fields, log_tail array conversion, text output |
| GitHub URL | 4 | Valid URL, <2000 chars, truncation |
| File Save | 4 | Write, content match, success/failure returns |
| Singleton Lifecycle | 3 | Init, re-init, shutdown |

### Test Fixture

Tests use `CrashReporterTestFixture` which creates a temp directory, resets the singleton, and cleans up on destruction. Helper methods `write_crash_file()` and `write_log_file()` create synthetic test data.

---

## Resolving Backtraces

The backtrace addresses in crash reports are raw pointers. To resolve them to file/line:

```bash
scripts/resolve-backtrace.sh <version> <platform> <addr1> <addr2> ...
```

This downloads `.sym` files from the releases R2 bucket and uses `addr2line` to resolve. Symbols are cached in `~/.cache/helixscreen/symbols/`.

### Shared Library Addresses

Not all backtrace frames come from the main binary - some are in shared libraries (libc, libpthread, etc.). The crash-worker's symbol resolver (`server/crash-worker/src/symbol-resolver.ts`) detects these automatically:

- After computing `file_offset = address - load_base`, if the offset is negative or exceeds the last known symbol address (+ 1MB margin), the frame is labeled **`<shared library>`** instead of being resolved against the main binary's symbol table.
- Without this, libc addresses (e.g., `0x7fff80012345`) get force-matched to the nearest binary symbol and produce garbage symbol names.
- The Python telemetry tool (`scripts/telemetry-crashes.py`) has equivalent logic via `is_shared_lib_addr()`.

Shared library frames are expected in crash backtraces - they indicate the crash unwind passed through system code (e.g., `__libc_start_main`, signal handlers).
