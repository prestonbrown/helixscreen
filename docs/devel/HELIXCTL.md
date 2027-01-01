# helixctl — Remote Control & UI Driving

The helixctl client drives a running HelixScreen instance over JSON-RPC 2.0. It
replaces the old `-p`/`--panel` launch flags: instead of booting the binary
directly into a panel or overlay, you boot it once and then navigate, click,
fill fields, toggle switches, scroll, and capture screenshots from the command
line — with the **real widget lifecycle** (`init_subjects` / `create` /
`on_activate` / teardown), not empty shells.

This is the tool the screenshot pipeline uses, and the way to bring up any
panel/overlay/modal for debugging.

> ### ⚠️ Always pass an explicit socket
>
> A bare `helix-screen ctl` resolves to a **fixed per-user path**
> (`$XDG_RUNTIME_DIR/helixscreen-control.sock`, else `/tmp/helixscreen-control.sock`).
> With two instances up it silently drives **whichever started first** — and a command
> that lands on the wrong instance still reports success. That is how you end up
> "verifying" a change against someone else's app.
>
> Anyone running in a worktree, or alongside another agent or terminal session, must
> pick a unique path on **both** sides:
>
> ```bash
> # Derive one from the worktree so it is stable across restarts and unique per tree
> export HELIX_SOCK=/tmp/helix-$(basename "$(git rev-parse --show-toplevel)").sock
>
> ./build/bin/helix-screen --test --remote-socket "$HELIX_SOCK" &
> ./build/bin/helix-screen ctl -s "$HELIX_SOCK" navigate settings
> ```
>
> **A private socket is not full isolation.** `--remote-socket` moves the control
> socket; it does not move the config-dir flock, so a second instance still collides
> on config. For a genuinely independent instance set `HELIX_CONFIG_DIR` as well —
> see [Running a fully isolated second instance](#running-a-fully-isolated-second-instance).
>
> Before trusting any UI result, confirm what is running: `pgrep -x helix-screen`.

## One binary — `ctl` / `repl` subcommands

There is **no separate `helixctl` binary**. The client is folded into
`helix-screen` and reached via subcommands (they dispatch before any
app/display initialization, so they start instantly and never touch the UI):

```bash
helix-screen ctl <command> [args]     # one-shot command
helix-screen ctl -s <socket> <cmd>    # against an explicit socket
helix-screen ctl -C <path> <cmd>      # resolve this command's target inside <path>
helix-screen repl                     # interactive REPL
helix-screen ctl                      # no command → also drops into the REPL
```

> **Dev/test only.** The entire remote-control subsystem (server, transports,
> and this client) is compiled in **only when `HELIX_ENABLE_REMOTE_CONTROL` is
> defined** — the default for every DEVELOPER build, native or cross. A plain
> `make -j` builds it and so does `make PLATFORM_TARGET=<t>` or `make <t>-docker`,
> so a test rig is drivable from your desk without remembering a flag. The
> PRODUCTION packaging/release builds exclude it entirely (no code, no
> overhead): `make package-*` sets `HELIX_PACKAGING=1`, CI's release workflow
> passes it explicitly, and `make release-*` refuses outright to package a
> binary whose `.build-features` stamp says the server is in it. Opt out of a
> dev build with `make PLATFORM_TARGET=<t> ENABLE_REMOTE_CONTROL=no`.
>
> **`--help` lists the `--remote*` flags either way, so it cannot tell you which
> build you have.** The CLI parser is compiled in unconditionally: a packaged
> binary advertises `--remote`, `--remote-socket`, `--remote-transport` and the
> HTTP pair, accepts them without complaint, and starts no server — while `ctl`
> and `repl` are rejected as unknown arguments and the app tries to boot a second
> instance instead. Interrogate the binary, not the help text:
> `strings -a <bin> | grep -c list_callbacks` is `0` when the subsystem was
> filtered out. Confirmed 2026-08-27 on a CB1 running packaged 0.99.116 (`0`,
> `ctl` refused) against a K2 Plus running dev 0.99.117 (`2`, `ctl ping` → `pong`).
>
> **The matching deploy turns it on for you.** The build flag alone is only half
> the story: the server still listens only under `--remote`, and the init scripts
> exec the launcher with no arguments. The link rule records the choice in
> `build/<platform>/bin/.build-features`, and every `make deploy-*` reads it and
> sets `HELIX_REMOTE_CONTROL=1` in the device's `helixscreen.env` before starting
> the app — so a device built with `ENABLE_REMOTE_CONTROL=yes` is reachable with
> `ctl` as soon as the deploy finishes. `helixscreen.env` is excluded from every
> deploy, so the setting survives redeploys; put `HELIX_REMOTE_CONTROL=0` there to
> opt back out and it will be left alone.

### Machine-readable output — `--json`

`helix-screen ctl --json <command>` prints the raw JSON-RPC `result` on one line and
exits 0. A **server** error prints the raw `error` object to stderr and exits non-zero;
a **client-side** usage error (unknown command, missing argument, no instance at the
socket) stays human-readable on stderr and also exits non-zero. This split means a
script can trust the exit code without inspecting the payload, while a typo still
produces a sentence rather than a protocol object.

The REPL ignores `--json` — formatted output is the reason the REPL exists.

    helix-screen ctl --json current | jq -r .panel
    helix-screen ctl --json resolve row_devices | jq -r .path

Options are the same in both modes: `-s/--socket <path>` picks the instance,
`-C/--cwd <path>` scopes the command (see [the working directory](#the-working-directory)).

## Enabling the server

The control server runs as a background thread inside `helix-screen`.

| How | When it starts |
|-----|----------------|
| `--test` | Auto-enabled (no extra flag needed) |
| `--remote` | Opt-in for a non-test build |
| `--remote-socket <path>` | Override the socket path (default below); implies `--remote` |

```bash
# Boot a mock instance with the server up
./build/bin/helix-screen --test --skip-wizard --remote -vv &

# Drive it
./build/bin/helix-screen ctl navigate controls
./build/bin/helix-screen ctl ls
```

`--skip-wizard` suppresses the first-run wizard so automation lands on the home
panel. (It replaces the old side effect where `-p <panel>` implicitly skipped
the wizard.)

## Running headless (CI, ssh, containers)

Driving the UI needs no display server. SDL's dummy video driver is enough:

```bash
SDL_VIDEODRIVER=dummy ./build/bin/helix-screen --test -vv --remote-socket /tmp/hs.sock &
./build/bin/helix-screen ctl --socket /tmp/hs.sock navigate filament
./build/bin/helix-screen ctl --socket /tmp/hs.sock screenshot /tmp/filament.png
```

LVGL asks SDL for an accelerated renderer, which the dummy driver cannot
provide. The SDL backend catches that and retries with the software renderer, so
no extra environment variable is needed — you'll see
`Using software renderer (no GPU acceleration)` in the log. (Setting
`SDL_RENDER_DRIVER=software` yourself also works and skips the failed first
attempt.)

Audio is silenced the same way automatically: `main()` notices
`SDL_VIDEODRIVER=dummy` and forces `SDL_AUDIODRIVER=dummy` (unless you've
exported `SDL_AUDIODRIVER` yourself — that wins). Without it, a headless
run still opens the real PulseAudio/PipeWire/ALSA device and audibly beeps
through the desktop speakers on every `ctl click`. The `[SDLSound]` log
line names the driver actually in use, so `driver 'dummy'` is the visible
signal it took effect.

Screenshots are fully rendered in headless mode: capture goes through
`lv_snapshot_take()`, which re-renders the object tree into its own buffer
rather than reading back the display surface.

`scripts/screenshot.sh` switches to the dummy driver on its own when neither
`DISPLAY` nor `WAYLAND_DISPLAY` is set; `HELIX_HEADLESS=1` forces it on a
machine that does have a display.

## Transports (socket | HTTP)

The server speaks JSON-RPC over one of two transports, selectable at runtime:

| Flag | Default | Meaning |
|------|---------|---------|
| `--remote-transport socket\|http` | `socket` | Which transport to bind |
| `--remote-socket <path>` | see below | Unix-socket path (socket transport) |
| `--remote-http-bind <host>` | `127.0.0.1` | HTTP bind address (implies http) |
| `--remote-http-port <n>` | `7130` | HTTP TCP port (implies http) |

**Unix socket** (default) — local, owner-only (0600), no network exposure. The
`ctl`/`repl` client speaks this.

The **server** binds the first directory its own context yields:
1. `--remote-socket <path>` (explicit)
2. `$RUNTIME_DIRECTORY/` (systemd units)
3. `$XDG_RUNTIME_DIR/`
4. `/tmp/`

The **client** searches every directory it might find a server in, because it
usually runs in a different context than the server: a systemd service has
`$RUNTIME_DIRECTORY` and no `$XDG_RUNTIME_DIR`, an ssh session has the reverse.
1. `--remote-socket <path>` / `helix-screen ctl -s <path>` (explicit)
2. `$RUNTIME_DIRECTORY/` (systemd units)
3. `$XDG_RUNTIME_DIR/`
4. `/run/helixscreen/` (a client-side guess for systemd's
   `RuntimeDirectory=helixscreen`, used when the client's own context has
   neither env var set - an ssh session never inherits the service's)
5. `/tmp/`

Exactly one live socket among those directories is used automatically; more
than one makes the client refuse to guess rather than silently pick one and
drive the wrong app (see "More than one instance" below).

`$RUNTIME_DIRECTORY` comes from `RuntimeDirectory=helixscreen` in
`config/helixscreen.service` and has to outrank `/tmp`: that unit also sets
`ProtectSystem=strict`, which leaves `/tmp` read-only, so a socket there cannot
be bound on any systemd install. Both sides resolve their own directory through
`src/remote/unix_socket_transport.cpp#control_socket_dir`; the client's wider
search is `src/remote/unix_socket_transport.cpp#control_socket_search_dirs`.

**HTTP/TCP** — a minimal `POST /rpc` JSON-RPC endpoint. Binds loopback by
default; LAN exposure is opt-in via `--remote-http-bind`. It is separate from
Web Setup, which the screen server serves (`WEB_SETUP.md`); both default to port
7130, so set `--remote-http-port` when Screen Sharing is on in the same instance.

The endpoint carries the full command set with none of the Unix socket's 0600
protection, so a bind to anything outside `127.0.0.0/8` refuses to start unless
`HELIX_REMOTE_HTTP_TOKEN` is set to at least 16 characters. Once set, every
request needs `Authorization: Bearer <token>` or it gets `401`. The token comes
from the environment, not a flag, because `argv` is readable through `/proc`.

```bash
./build/bin/helix-screen --test --remote --remote-transport http --remote-http-port 7130 &
curl -s -X POST http://127.0.0.1:7130/rpc \
  -d '{"jsonrpc":"2.0","method":"ping","id":1}'
# {"id":1,"jsonrpc":"2.0","result":"pong"}
```

### More than one instance

The well-known socket path is a fixed per-user location, so two instances want
the same file. On a device there is only ever one; on a dev box there are easily
two — two agent sessions, two worktrees, or an accidental double start.

The first instance owns the well-known path. A second one **does not take it**:
it probes with a `connect()`, finds a live owner, and parks on
`helixscreen-control-<pid>.sock` beside it, logging a warning. Both stay
reachable, and neither gets silently hijacked.

The client resolves the same way, across every directory in its search list: one
live well-known socket anywhere is used automatically. If more than one
directory has a live well-known socket - two unrelated apps, each the first
instance in its own context, such as a systemd service and a developer's second
build in an ssh session - the client refuses to guess and lists every one,
exactly as it does for pid-suffixed instances below.

If no well-known socket is live anywhere, the client looks for pid-suffixed
instances instead: exactly one is used automatically, and several make it
refuse to guess, with the same message either way:

```
$ helix-screen ctl ls
Error: several HelixScreen instances are running. Pick one with -s:
  --socket /run/user/1000/helixscreen-control-48211.sock
  --socket /run/user/1000/helixscreen-control-51907.sock
```

**With more than one app up, check which one you are driving before trusting a
UI or gesture result.** A command that lands on the wrong instance still
reports success. `pgrep -x helix-screen` is the quick sanity check.

Stale socket files are cleaned up at server start, not at exit: a `SIGTERM`
fast-exit deliberately skips teardown, so files outlive their process. Each
start sweeps `helixscreen-control-<pid>.sock` files whose pid is gone. The
sweep keys on that pid rather than a `connect()` probe — a probe cannot tell a
crashed instance from one that has called `bind()` but not yet `listen()`, and
unlinking that one would strand it.

### Running a fully isolated second instance

The auto-fallback above keeps two instances *reachable*, but it does not make them
*independent* — and it only kicks in by accident, after the collision. If you are
deliberately running a second app (a worktree, a parallel agent session, an
experiment against a different config), pin both axes up front:

| Axis | Flag / env | Without it |
|------|-----------|------------|
| Control socket | `--remote-socket <path>` (and `ctl -s <path>`) | Second instance parks on a pid-suffixed path; a bare `ctl` drives whichever started first |
| Config dir + flock | `HELIX_CONFIG_DIR=<dir>` | Second instance contends for the same settings.json and single-instance lock |

You need **both**. `--remote-socket` alone still collides on config.

```bash
# One block, per worktree — stable across restarts, unique per tree
TREE=$(basename "$(git rev-parse --show-toplevel)")
export HELIX_SOCK="/tmp/helix-$TREE.sock"
export HELIX_CONFIG_DIR="/tmp/helix-config-$TREE"

# The config dir must already exist. The app does not create it — it fails with
# "Cannot open lock file .../.helix-screen.lock: No such file or directory".
mkdir -p "$HELIX_CONFIG_DIR"

HELIX_CONFIG_DIR="$HELIX_CONFIG_DIR" \
  ./build/bin/helix-screen --test --remote-socket "$HELIX_SOCK" \
  > "/tmp/helix-$TREE.log" 2>&1 &

./build/bin/helix-screen ctl -s "$HELIX_SOCK" navigate settings
./build/bin/helix-screen ctl -s "$HELIX_SOCK" screenshot "/tmp/$TREE.png"
```

Deriving both names from the worktree basename means two agents in two trees never
collide, and re-running in the same tree reuses the same paths instead of littering
`/tmp` with pid-suffixed sockets.

**An empty `HELIX_CONFIG_DIR` is isolated for the lock and socket, not for the printer
address.** Finding no `settings.json` there, `Config` bootstraps one from
`~/.helixscreen/settings.json.backup` (`[Config] Config missing — restoring from backup:` in
the log). That inherits the real `moonraker_host`, so a run **without** `--test` opens a
WebSocket to the actual printer. Keep `--test` (the mock client ignores the host entirely), or
name the target with `--moonraker ws://HOST:7125`, which takes precedence over the saved host.
The flag is `--moonraker`; there is no `--moonraker-url`.

**A hand-written `settings.json` presets nothing unless it carries `config_version`.** A config
whose `config_version` is absent or 0 is read as the packaged tarball default and replaced
wholesale from the rolling backup (`[Config] Loaded config is a tarball default (no
config_version) — restoring from backup:`), which is how a Moonraker web update recovers real
settings after `rmtree()`. Every value you thought you set is then the backup's. Copy a real
`settings.json` and edit it, or read the value back from the log rather than trusting the file
you wrote.

**A copy deployed beside the printer's install leaves the printer's shared state to that
install.** A dev build in another directory on the printer (`make deploy-pi
PI_DEPLOY_DIR=~/helixscreen-dev`, then started by hand, without `--test`) is not the install the
host's service starts. The service definitions say which one is
(`helix::install_provenance::is_printers_install`: the systemd unit's `WorkingDirectory=`, an
init script's `DAEMON_DIR=`), and a copy they do not name, while they name another live install,
neither runs `config/restore-user-config.sh` at startup (no links from its `config/` into
`printer_data/config/helixscreen/`, no `.pre-restore` files) nor runs the plugin self-heal (no
`install.sh --relink`, no Moonraker restart), and it never writes or removes the rolling settings
backups in the state dir and `$HOME/.helixscreen`, though it still restores a missing config from
them as described above. `install.sh --relink` itself never re-points a Moonraker plugin link
that resolves into another live HelixScreen install. The app's self-heal runs `--relink-owner`,
which takes such a link back (the tree a migration to a new install root left behind), and runs it
only when no service definition names another install. A copy started this
way still reads and writes its own `config/`, and it still talks to the real Moonraker, so a
print command from it is a real one.

`HELIX_CONFIG_DIR` is documented in `ENVIRONMENT_VARIABLES.md`.

## Commands

`helix-screen repl` (or `helix-screen ctl` with no command) drops into an
interactive REPL — line editing, history, tab completion — whose prompt is a
live breadcrumb of the navigation stack, e.g. `controls / motion_panel_0 > `.

### Navigation (filesystem metaphor)
| Command | Meaning |
|---------|---------|
| `ping` | Health check — answers `pong` once the control server is accepting |
| `status` | Panel, connection state, and printer status in one response |
| `navigate <panel>` | Go to a base panel, exactly as tapping its navbar button does — **pops any open overlay stack**, honours the connection/Klipper gating (a blocked panel is an error, not a silent no-op), and a second `navigate home` while already on Home resets the carousel |
| `cd <container>` | Move the working directory — see below. **No UI side effect** |
| `go_back`, `back` | Close the topmost open modal the way ESC does (its `on_dismiss` runs), and only when none is open pop the current overlay. The reply's `closed` says `modal` (with its component name), `overlay` or `nothing` |
| `help`, `?` | Print the command list (same as `-h`/`--help`) |
| `current`, `pwd` | Show the panel, overlay stack, and working directory |
| `resolve <target>` | Print the absolute locator a target resolves to |
| `list_panels` | List the registered base panels (the fixed `PanelId` set) |
| `perf` | What the UI has cost since start: `frames` (drawn, `render_ms_mean`, `slow` over `slow_over_ms`, `flushed_screens`), `rss_kb`, `peak_rss_kb`, `images` (app-wide image `decodes` and `decode_ms`, the decoded-image cache's `cache_max_kb` and `cache_used_kb`, and the `top` most-decoded sources by file name), and `overlays`, slowest last open first, each with `opens`, `builds` (opens that built the widget tree), `last_ms`, `max_ms`, `mean_ms`. An open is timed from `OverlayBase::show()` to the end of the first frame drawn after its queued push. The debug bundle carries the same object as `ui_perf` |
| `motion start`, `motion stop`, `motion flick <x> <y> <dx> <dy> [ms] [hz] [hold_ms] [press_ms]` | Measures how things move. `start` records until `stop`, which reports CPU and main-thread wakeups, the gaps between drawn frames (`frame_gap_ms`), the gaps between frames that moved scrolled content (`drag_step_gap_ms` under the finger, `glide_step_gap_ms` after it lifts), how long each touch waited to be read (`touch_read_delay_ms`), how old the newest touch was when its frame was drawn (`touch_age_at_frame_ms`), and what each flick glided (`throws`). `flick` plays a finger through a pointer device fed by a pipe, so events arrive at `hz` a second whatever the app is doing. PERFORMANCE.md § "Measuring motion" |
| `wake`, `screensaver off` | Reset the idle timer / dismiss the screensaver |
| `screensaver <name>` | Preview a saver by its stable registry name (`maze`, `flipclock`, `aqua`, `highfly`, ...) the way Test Screensaver does. The reply names what `runs` (a saver too heavy for the board runs its fallback), or says `started: false` when a saver is already up. `screensaver off`, in any case, is `wake` |

### The working directory

The REPL keeps a **cwd**, and every target resolves relative to it. `cd` into
the row you are working on and then type short names instead of long ones:

```text
controls > cd settings_list
controls / settings_list > ls              # just this subtree, not the screen
controls / settings_list > click 'toggle[1]'
controls / settings_list > cd ..
controls >
```

`cd` is a **pure move**. It changes where later commands resolve from and never
touches the UI — unlike the old `cd <widget>`, which reached its destination by
*clicking* it, so a mistyped destination could dispatch a real event on a live
printer. To make something happen, use `click`; to go somewhere, use `cd`. The
two hierarchies meet at exactly one point: `cd ..` goes up one container, and at
an overlay's root it pops the overlay, because an overlay *is* just a widget in
that tree.

`cd` alone (or `cd /`) returns to the active root — whatever is frontmost on
screen.

**The cwd follows navigation.** Anything that swaps the frontmost thing on
screen — `navigate`, a `click` that opens an overlay, `go_back`, a modal
appearing — resets the cwd to the new root. The client watches the `root_path`
that `get_current` reports rather than guessing which commands navigate, so a
click that *turned out* to open an overlay is handled the same as an explicit
`navigate`. A cwd can therefore never address a subtree that has been torn down.

The cwd lives in the **client**, as a path string re-resolved on every command.
Caching a widget pointer across commands would be a use-after-free the first
time an overlay closed or hot reload rebuilt the panel underneath it.

One-shot `ctl` has nowhere to keep a cwd between processes, so it takes `-C`:

```bash
helix-screen ctl -C s/settings_list click 'toggle[1]'
helix-screen ctl -C s/settings_list ls
```

#### On the wire

The cwd is purely a client-side convenience; the server stays stateless. Anything
speaking JSON-RPC directly (the HTTP transport, a script) gets the same behavior
from two additions:

| Field | Where | Meaning |
|-------|-------|---------|
| `scope` | request param on any widget command | Absolute locator to resolve `name`/relative `path` inside. Omitted or unresolvable means the whole active screen plus the top layer, exactly as before |
| `root_path` | `get_current` response | Absolute locator of the frontmost panel, overlay or modal |

An **unresolvable `scope` is deliberately not an error** — a client's cwd can go
stale under it, and falling back to a screen-wide search beats refusing every
subsequent command.

```bash
curl -s -X POST http://127.0.0.1:7130/rpc -d '{"jsonrpc":"2.0","id":1,
  "method":"click","params":{"name":"toggle[1]","scope":"s/main/settings_list"}}'
```

### Introspection & widget interaction
| Command | Meaning |
|---------|---------|
| `ls`, `describe_screen` `[target]` | List on-screen widgets: name, `path`, `layer`, type, available actions. With a target, list only that widget's subtree (plus the widget itself); with no target, the working directory. The response also carries `topmost_layer` and `active_screen` — compare an entry's `layer` against `topmost_layer` to tell a frontmost widget from one stacked behind it — and `scope` whenever the listing was confined to a subtree. The REPL's rendering groups widgets by what you can do to them, with a final `(inert)` line for labels, icons and containers that carry no action (repeats collapsed as `name x6`) |
| `list_components` | List the XML components registered so far (they register on first use): panels, overlays, modals, cards, rows |
| `list_callbacks` | List every registered event-callback name (overlay/modal open-handlers, button callbacks). Names only — nothing is fired |
| `click <target> [--force]` | Tap a widget: `short_clicked` then `clicked` (also toggles switches/checkboxes). A hold is `long_press` |
| `set_value <target> <v> [--force]` | Set a value (slider, switch, dropdown, textarea) |
| `scroll <target> [dx dy]` | Scroll a widget into view, or by a delta. Into view scrolls every scrollable ancestor, then fails naming the ancestor that still clips the widget if it is not visible |
| `focus <target>` | Focus a widget through its input group. Fires the real `LV_EVENT_FOCUSED`, so a registered textarea raises the on-screen keyboard. A field that already has focus gets no second event; `click` raises the keyboard either way, without moving focus. Fails if the widget is not in an input group |
| `text` | With no target, list every visible label on the current screen in reading order (top to bottom, then left to right); with a dialog open, only the dialog's labels, under a line naming it (`dialog` in `--json`): `y= x= "text" name path`, one per line; `--json` returns the same as a `labels` array. Hidden subtrees, empty labels and labels scrolled or clipped out of view are left out |
| `text <target>` | Read a widget's text: `lv_label`, `lv_textarea`, or `lv_dropdown` (its selected option). Descends into a composite (e.g. a button wrapping a label) the same way `click` descends to a value-control. Raises rather than returning `""` if the widget has no text concept at all — an empty label and "not a text widget" are different facts |
| `state <target>` | Read a widget's LVGL states and flags: `checked`/`disabled`/`focused`/`pressed` as booleans plus an active-`states` array, and `hidden`/`clickable`/`scrollable` under `flags`. Descends a composite row to its control, matching what `click`/`set_value` act on; when it descends, a `target` subobject carries the named widget's own `path` + `flags` (a hidden row's inner switch carries no flag of its own). A HIDDEN widget still resolves by name (only `ls` filters hidden subtrees), so `bind_flag_if` and `disabled=`-prop contracts are assertable here |
| `set_text <target> <text>` | Overwrite a **label's** text. Resolves the target the same way `text` reads it, so a composite works. For labels the app sets imperatively — a value that comes from a backend field rather than a subject, so `set` cannot reach it (e.g. the AMS loading-error message). A label driven by `bind_text` is restored the next time its subject changes; set the subject instead when one exists |
| `geom <target> [depth]` | Measured geometry: position, size, declared-vs-computed size, flex/scroll state |
| `overflow [target]` | Every visible widget whose content reaches past its box, with the px past each edge and whether it `scrollable` (else the excess is clipped). One call finds a stray scrollbar or a clipped row anywhere on screen. A label that dots, scrolls or clips its text is left out: it truncates by design. Intentional scrollers, such as the home carousel, are listed too |
| `get_const [scope] <name>` | Resolve an XML `#const` to the value the renderer actually sees |

### Synthetic pointer — testing gestures

`click` sends `SHORT_CLICKED` then `CLICKED` straight to the widget: widget-level
events with no input device and no coordinates behind them. That is right for "press this button",
but it cannot exercise anything gestural. Code that reads `lv_indev_active()` or
`lv_indev_get_point()` sees nothing, long-press timers never start, and LVGL's
scroll-versus-click arbitration never runs.

These commands drive a second, `ctl`-owned pointer device through **LVGL's real
input pipeline**, so gestures behave exactly as they do under a finger.

| Command | Meaning |
|---------|---------|
| `press <x> <y>` | Put the pointer down at screen coordinates x,y |
| `move <x> <y>` | Move it — a drag while pressed, a hover while released |
| `release [x y]` | Lift it, at x,y if given, otherwise where it currently is |
| `long_press <x> <y> [hold_ms]` | Press at x,y, hold past the long-press threshold, then release - the whole gesture inside one request |
| `tap <x> <y>` | Press and release at x,y. `click <x> <y>` is the same command |
| `key <name>...` | Press and release D-pad keys in order through the key navigator, as a TV remote does: `up`, `down`, `left`, `right`, `ok`, `back`, `backspace`, `tab`, `shift-tab`. Prints the focused widget's path and whether it is in edit mode. `back` closes an open modal first (reply `closed: ["modal:<component>"]`), as `go_back` does |

Each command returns only after LVGL has sampled the device twice, so sequences do
not race the indev timer.

Every pointer command counts as activity before it sets the pointer state, but the
display wakes only on the main loop's next idle tick, after the pointer may already
have been read. On a sleeping, dimmed or screensaver-covered display that first
`press` or `tap` can therefore be taken as the wake touch and cancel without
clicking, depending on whether LVGL's read timer runs before that tick. Send `wake`
first when the display may be idle. `ctl` cannot reliably produce a wake touch either;
the swallow of a real one (`SCREENSAVERS.md` § Waking) is covered by `[wake_swallow]`
in the unit suite.

The device is created lazily on the first pointer command and coexists with the
real SDL/evdev pointer; LVGL supports multiple pointer indevs. Instances that never
receive a pointer command never register it.

**`press`, `sleep`, `release` assembles a long press too.** Every `ctl` invocation is its
own process and connection, but the press stays latched between them: the synthetic
pointer reports its latched state on every read (`src/application/remote_pointer.cpp#read_cb`),
so LVGL keeps sampling a held press on its own timer while the shell sleeps - exactly as
under a resting finger. Sleep past the configured long-press time with a margin (0.7s
covers the default). `long_press` does the whole gesture in one request: it latches the
press, holds without touching the pointer, then releases
(`src/remote/remote_control_server.cpp#handle_pointer_long_press`), and it sizes the hold
itself.

`hold_ms` is optional. Omitted, the server derives the hold from the **configured**
long-press time (`InputSettingsManager::get_long_press_time()`, the Touch & Input
setting) plus a margin - `pointer_long_press_hold_ms()` in `include/remote_pointer.h#pointer_long_press_hold_ms`.
Two reasons it is derived rather than hardcoded: LVGL starts counting from the sample
that first reports the press, not from the moment the command ran, so a hold of exactly
the threshold races the indev timer and intermittently lands a plain click; and raising
Long Press Time in settings would otherwise silently turn `long_press` back into a click.
Pass `hold_ms` only when the gesture itself needs a specific duration. The response
reports `held_ms`.

```bash
# Long-press a key and lift in place
helix-screen ctl long_press 100 300

# Slide from one widget onto another before lifting
helix-screen ctl press 100 300
helix-screen ctl move 100 260
helix-screen ctl release

# Drag to scroll a list, proving a tap does NOT fire mid-scroll
helix-screen ctl press 400 200
helix-screen ctl move 400 160
helix-screen ctl move 400 120
helix-screen ctl release
```

Separate commands are right for those last two: what matters is where the pointer goes,
not how long it rests, and the press stays latched between connections. `long_press`
always ends in its own release (`src/remote/remote_control_server.cpp#handle_pointer_long_press`), so a
hold-then-slide gesture - long-press to raise a popover, then slide onto it - has no
single-command form.

Get coordinates from `geom <target>` — it reports each widget's absolute `x`, `y`,
`w` and `h`, so aim at a rect's center rather than guessing.

#### Home-grid layout without gestures

`home` edits the layout directly, in cells (`1.5` for a widget with half-cell
support). Each change is checked the way an Edit Mode drop is, against the widget's
span limits, its half-cell support and the cells already taken, then saved and
rebuilt live. A refusal says which rule it broke.

```bash
helix-screen ctl home                       # every page: grid size and placed widgets
helix-screen ctl home resize ams 4 1        # keep its position, change its span
helix-screen ctl home place ams 0 3 6 2     # col row w h [page]; adds a widget not yet placed
helix-screen ctl home remove fan_stack      # what Edit Mode's trash does
```

To start from a prepared layout instead, edit the saved config before launch. Under
`--test` that file is `settings-test.json` in the config dir, not `settings.json`,
and the layout sits at `/printers/<printer>/panel_widgets/home`.

#### Home-grid Edit Mode and the widget catalog

```bash
# 1. Enter Edit Mode - one long press anywhere on the home grid
helix-screen ctl navigate home
helix-screen ctl geom filament          # a tile's rect; its name is its config entry id (fan:1 for an added Fan)
# {"x": 40, "y": 120, "w": 100, "h": 50, ...}
helix-screen ctl long_press 90 145      # centre of that rect

# 2. Open the widget catalog - click the nav bar's "+", NOT a second long press
helix-screen ctl click nav_btn_edit_add
helix-screen ctl ls

# A tile's actions: tap the tile to select it, tap it again to open its callout,
# then click a row (tile_callout_configure, tile_callout_remove)
helix-screen ctl click 90 145
helix-screen ctl click 90 145
helix-screen ctl click tile_callout_remove
```

A row clicked by name acts at once: a click with no input device behind it skips the rows'
300 ms tap lockout (`include/tap_lockout.h`). A row tapped by coordinates (`ctl tap <x> <y>`)
goes through the synthetic pointer like a finger, so a tap within 300 ms of the card's first
frame is dropped; the log says so at info (`Row tap ignored`).

The grid handlers are registered on `carousel_host`, the grid's own container
(`ui_xml/home_panel.xml#carousel_host`), and a press reaches them by bubbling. Page containers
bubble by their component (`ui_xml/components/home_page_container.xml`),
`set_event_bubble_recursive()` re-flags every descendant of a page container after its widgets
are populated (`src/ui/home/ui_panel_home.cpp#populate_page`), and the carousel keeps its scroll
container and tiles bubbling through every page-count change because `build_carousel` sets that
as a carousel property (`src/ui/components/ui_carousel.cpp#carousel_set_bubble_events`). So aiming at a
tile is fine - it is not necessary to hit the gutter between tiles.

**Open the catalog with `click nav_btn_edit_add`, not a second long press.** The long press
that enters Edit Mode selects nothing and does not start dragging the widget under it,
however long it is held: `enter()` marks that hold inert (`src/ui/home/grid_edit_mode.cpp#enter`), and
an inert hold's long press does nothing. Inside Edit Mode a long press grabs: it picks up the
selected widget, or the widget under the press once it selects it, and opens the catalog only on
empty grid with nothing selected (`src/ui/home/grid_edit_mode.cpp#handle_long_press`). The nav bar's `+`
(`ui_xml/navigation_bar.xml#nav_btn_edit_add`) goes straight to
`HomePanel::open_widget_catalog()` (`src/xml_registration.cpp#register_xml_components`) with no
such condition, so it is the case that always works.

The recipes below enter Edit Mode with `long_press` and pick a widget up with a `press` and
short `move` steps. A `press`, `sleep`, `release` is a hold like any other: on the grid outside
Edit Mode it enters Edit Mode and selects nothing, however long the sleep; inside Edit Mode, on a
widget, it grabs that widget.

**Swiping works in Edit Mode as it does outside it.** While no widget gesture owns the pointer (a
press armed on a widget, a drag or a resize) and the widget catalog is closed, the
carousel swipes, and a swipe, or a flick that starts on a widget, reaches the next-page slot
past the last page, whose + adds a page and which is a drag's drop target
(`src/ui/home/ui_panel_home.cpp#apply_edit_swipe_policy`).
Swipe on empty grid:

```bash
helix-screen ctl press 620 160
helix-screen ctl move 420 160
helix-screen ctl move 180 160
helix-screen ctl release 180 160
```

**A press on a widget moves it, unless it flicks.** A press on any widget, selected or not, holds
the page swipe off until it lifts or grabs. Past the drag threshold, a release within 150 ms of
the finger starting to move is a flick and turns the page; a pointer still down after that grabs
(`src/ui/home/grid_edit_mode.cpp#resolve_pending_press`). Each ctl command is a separate process,
and the gap between a `move` and the next command is often longer than that, so through ctl a
press on a widget that moves is a drag; swipe from empty grid. A drag selects the widget and
moves it under the pointer, or resizes it when the press landed in a resizable widget's edge
band. The release commits. A release that lands away from its
press never changes the selection, so a drop the grid rejects leaves the dragged widget selected
(`src/ui/home/ui_panel_home.cpp#on_home_grid_clicked`):

```bash
helix-screen ctl geom temp_graph                  # a tile's rect: aim at its centre, CX,CY
helix-screen ctl press $CX $CY                    # arms on the tile, selected or not
for d in 20 40 60; do helix-screen ctl move $((CX - d)) $CY; done   # drags
helix-screen ctl release $((CX - 60)) $CY         # drops
```

**Dragging onto the next-page slot.** This is the only way to add a page. Carry a grabbed widget
to the right edge of the last page and leave the pointer there: the press stays latched between
commands and LVGL keeps sampling it, so the edge push carries the widget across the border and the
page flips onto the slot.
Releasing there creates the page, with the widget at the dropped cell; moving back across
before the release creates nothing. On an 800px-wide window:

```bash
helix-screen ctl press $CX $CY                    # arms the grab
for x in $((CX + 20)) $((CX + 40)) 730 760 785 795; do helix-screen ctl move $x $CY; done
sleep 1.5                                         # the push crosses, the page flips
helix-screen ctl release 795 $CY
helix-screen ctl get home_populated_pages         # one more than before, see below
```

The populated page count rises by one only when the dragged widget's page keeps a widget. A drag
of a page's last widget empties that page, which then stops counting: a page other than the main
page is removed, and the main page stays but holds no placed widget, so the count stays the same.

**When the long press appears to do nothing**, check the suppressors before suspecting the
pointer. `should_suppress_edit_mode()` (`src/ui/home/ui_panel_home.cpp#should_suppress_edit_mode`) drops it when:

| Condition | How to check |
|-----------|--------------|
| Home edit mode is off in Touch & Input (#1245) | `ctl get settings_home_edit_mode_enabled` - check this first |
| The lock screen is up | `ctl ls` shows the PIN pad as the topmost layer |
| The press target is a drag surface (an arc, a slider, or an object marked by `helix::ui::mark_drag_surface()`, such as a homed Toolhead plate) | those consume drags - aim at a different part of the tile |

It also refuses while a scroll object is active on the indev, but that never stops a stationary
long press: LVGL clears the scroll object on every new press and sends LONG_PRESSED only while
none is set (`indev_proc_press`: `lib/lvgl/src/indev/lv_indev.c#"if(indev->pointer.scroll_obj == NULL && indev->long_pr_sent == 0) {"`).

The handler also ignores a long press while the carousel rests on a page it does not act on, one
the arrow buttons paged to while the widget catalog is open
(`src/ui/home/ui_panel_home.cpp#carousel_on_scoped_page`).

Drift is not a factor with `long_press`: entering Edit Mode also requires a stationary
hold (`src/ui/home/ui_panel_home.cpp#on_home_grid_long_press`), and the synthetic pointer never moves during it.

**`home_edit_mode` is a read-only reflection - do not `set` it.** `ctl set home_edit_mode 1`
returns success and does not enter Edit Mode. The subject is written by
`GridEditMode::enter()` (`src/ui/home/grid_edit_mode.cpp#enter`) / `exit()`
(`src/ui/home/grid_edit_mode.cpp#exit`); setting it by
hand only changes what observes it: the nav bar's edit buttons unhide
(`ui_xml/navigation_bar.xml#nav_btn_edit_add`) and its other buttons disable
(`ui_xml/navigation_bar.xml#nav_btn_home` and the buttons after it), the page badge shows when
more than one page is populated (`ui_xml/home_panel.xml`), and a camera widget drops its stream
to 2 fps (`src/ui/panel_widgets/camera_widget.cpp#update_stream_fps`). Clicking the `+` then still does nothing, because
`HomePanel::open_widget_catalog()` no-ops unless `grid_edit_mode_.is_active()`
(`src/ui/home/ui_panel_home.cpp#open_widget_catalog`). A long press on the grid - `long_press`, or
`press`, `sleep`, `release` - is the only way in.

A **target** is one of:

| Form | Example | Means |
|------|---------|-------|
| name | `row_theme` | The widget of that name, searched inside the cwd |
| indexed name | `toggle[1]` | The 2nd `toggle` in the cwd, in document order (0-based) |
| glob | `'row_*'` | Every matching name — see below |
| relative path | `row_theme/toggle` | Walked down from the cwd; failing that, the tail of a widget's path anywhere under the cwd (or the screen and top layer) |
| absolute path | `@s/main/settings_list` | From the screen root, ignoring the cwd |

Paths are written in **names**, not child indices: `s/main_content/settings_list/row_theme`
rather than `s/15/1/1/2`. Each segment is the widget's name where that name is
unique among its siblings, `name[k]` where it is not, and a bare child index
only where the widget has no name at all. The `@` on an absolute path is
optional, since widget names never contain `/`.

**A path's tail is enough.** A relative path that is not a chain of children from the
cwd is read as the last segments of a widget's path, wherever it sits:
`click 'product_column/28'` or `click 'brand_column/ams_edit_pick_row_1'` find rows in a
scrolled list without the 8-segment absolute path. A segment is a name, `name[k]` or a
child index. On-screen widgets win over hidden ones. Several fits is an error that lists
their full paths (add a leading segment, or give the full path), and no fit lists the
widgets sharing the last segment. `geom` prints each widget's resolved name and its
real path segments, so what it reports can be typed back.

Name segments are also the stable ones. Inserting a row above the target shifts
every child index after it, but not a name — which matters because a locator is
something a person copies out of `ls` and retypes later.

An **all-numeric locator still resolves** exactly as it did before names were
introduced, so anything holding an older path keeps working.

`toggle[1]` counts matches *within the cwd*, which is what gives the ordinal a
meaning you can predict. Unscoped, it counts across the whole screen, where an
opening overlay can shift it — so `cd` first when you intend to use one.

A name segment that matches several siblings with no ordinal to pick between
them resolves to **nothing**, and the error names the candidates. Silently
taking the first is the same failure mode as #1179: a command that reports
success while acting on a widget the caller never addressed.

Name lookup resolves to the **topmost visible** match: hidden subtrees are
skipped, and among what remains the widget in the frontmost overlay wins
(the top layer outranks the active screen; later siblings outrank earlier
ones). Overlays stay in the tree when another is pushed on top of them, so
without this a name present in both would resolve to the one behind — a click
that reports success and does nothing.

Every command that takes a widget name uses this one lookup (`click`,
`set_value`, `scroll`, `focus`, `state`, `text`, `geom`, `screenshot --target`,
and `navigate <widget>`), so two commands given the same name land on the same
widget. `navigate <widget>` therefore accepts the same glob, `name[n]` and
resolved-name (`#` auto-indexed) forms as `click`. When a plain name matches
more than one visible widget, `click` and
`geom` list every match's path under `name_matches`; the reply's `path` (for
`geom`, `resolved_path`) is the one acted on, and the CLI prints the matches as a
warning on stderr so a wrong pick is never silent.

**A sleeping display hides the whole screen.** While the display is asleep,
dimmed under a screensaver or blanked, the active screen object itself is
hidden, so every widget on it has a hidden ancestor. `click`, `set_value`,
`scroll`, `focus`, `wake` and `navigate <widget>` (not `navigate <panel>`)
therefore wake the display and wait up to about a second for the active screen to show again before they resolve
anything. If it stays hidden, `click`'s refusal says the active screen is
hidden rather than blaming the widget.

Mutating responses echo `path` (the widget actually hit), `handlers` (its
registered event count, of every kind), and
`active_screen` (a `panel > overlay > overlay` breadcrumb). `click` also reports
`tap_handled`: whether a `clicked` or `short_clicked` handler sits on the widget
or on an ancestor its events bubble to. When none does, and the widget is not a
value control whose class acts on a tap itself, the response carries a `warning`
saying the tap does nothing there: the case of a widget whose only action is a
hold, which `ctl long_press <x> <y>` drives. Check
`active_screen` first when a command appears to do nothing: a first-run wizard
or an unexpected modal swallows input while every response still reads as
success.

A full-screen `ls` on a settings page runs to hundreds of entries. Scope it once
you know the row you want — `ls row_filament_auto_cooldown` returns that row and
its handful of children, `scope` in the response echoing the subtree root. With
a cwd set, a bare `ls` is already scoped to it.

**Wildcards.** A target name containing `*` (any run of characters, including
none) or `?` (exactly one) is matched as a glob against every visible named
widget on the active screen and the top layer:

```bash
helix-screen ctl ls 'row_*'          # every settings row, each with its subtree
helix-screen ctl ls '*cooldown*'     # find it without knowing the full name
helix-screen ctl click '*auto_cooldown*'
```

Quote the pattern so your shell doesn't expand it against the filesystem first.

`ls` lists **all** matches — that is the point of it — and reports `scope` as an
array plus a `matched` count when there is more than one. A match nested inside
another match is not a scope of its own: `row_*` on a settings page hits both
each row and the `row_icon` within it, and listing both would emit the icon
twice (once as a scope root, once inside its parent's subtree) and report a
doubled count. Only the outermost matches become scopes; the inner ones still
appear, in their parent's listing. `click`, `set_value`
and `scroll` instead require the pattern to identify **exactly one** widget: on
multiple matches they fail with the candidate names and `@path`s rather than
acting on whichever came first, since driving the UI somewhere unintended is
much worse than an error. Glob matching skips hidden subtrees, same as `ls`.

**Composite rows resolve to the control inside them.** A settings row is a
clickable container wrapping the actual switch/dropdown, so a naive
`click <row>` would fire CLICKED on the container and do nothing visible.
`click` and `set_value` therefore descend to a **value-control** (switch,
checkbox, slider, arc, dropdown, textarea) when the target isn't one itself and
its visible subtree holds exactly one — the response reports `descended_to` with
that child's path. Rows with no value-control (a category row that opens an
overlay) are clicked as-is, so navigation is unaffected. If several candidates
exist the container is clicked and they are listed under `candidates`, so you
can re-issue against a specific `@path`.


### `click` delivers a quick tap

`click` sends `SHORT_CLICKED` and then `CLICKED`, the two events a real quick
tap ends with, so a handler on either one sees it. App taps bind `clicked`
(`docs/devel/LVGL9_XML_GUIDE.md` § "Tap and hold"). If a handler deletes the
widget (a tap that closes its screen), nothing more is sent to it. A switch or checkbox is toggled and gets `VALUE_CHANGED` only; any other
checkable object is toggled, gets `VALUE_CHANGED`, and then the same two tap
events. `navigate <widget>` sends the same tap.

A hold is not a click: `ctl long_press <x> <y>` holds a real pointer past the
long-press time. That pointer takes its long-press time, scroll throw and
scroll limit from the Touch & Input settings when it is created, as the
touchscreen does, so a hold or a slow tap times the same through it.

### `click` refuses what a finger could not reach

`lv_obj_send_event(o, LV_EVENT_CLICKED)` lands on any object at all, so a
synthetic click reports success on widgets no real tap can activate. LVGL's
input device is stricter: it hit-tests on `LV_OBJ_FLAG_CLICKABLE` and gates
`PRESSED`/`PRESSING`/`CLICKED` on `!lv_obj_has_state(o, LV_STATE_DISABLED)`.

`click` now refuses a target that is **hidden** (its own flag or any ancestor's),
**not clickable**, or **disabled**, naming which. `set_value` refuses a disabled
control, which the user could not have changed; it does not require clickability,
because it also pokes labels.

```
$ helix-screen ctl click nav_icon_home_active
Error: Widget 'nav_icon_home_active' is not clickable - a real tap would not
reach it. Pass --force to send the event anyway.
```

`--force` sends it regardless and reports what was bypassed, so the transcript
cannot be mistaken for an ordinary click:

```json
{"clicked": "nav_icon_home_active", "forced": "not clickable", "handlers": 3}
```

Occlusion is NOT checked: a target underneath a modal still clicks. That needs
hit-testing against the layer stack rather than three flag reads.

The descent is **bounded to scaffolding**, in two ways. A target that already
carries a tap handler of its own (`clicked` or `short_clicked`) is acted on literally, never descended
into, and the search never tunnels past a descendant that carries one either.
Without those bounds a full-screen context-menu backdrop resolved onto whatever
single visible control the menu happened to contain and dispatched its event:
`click` on the AMS slot menu's backdrop reached the backup-slot dropdown and
sent `SET_RUNOUT` to the printer, from a click whose only intent was to dismiss
(#1179). To close a menu or overlay, clicking its backdrop now dismisses it;
`go_back` remains equivalent and is clearer about intent.

#### `geom` — why a widget is the size it is

`ls` tells you a widget exists; `geom` tells you how big it ended up and what it
asked for. The pair is what distinguishes "my widget is missing" from "my widget
is present but computed to zero", which look identical on screen.

```bash
helix-screen ctl geom details_catalog_selector
helix-screen ctl geom details_view 2      # recurse 2 levels into children
```

| Field | Meaning |
|-------|---------|
| `x`, `y` | Absolute screen coordinates (comparable against a screenshot) |
| `w`, `h` | Computed size |
| `content_w`, `content_h` | Inner area, padding excluded |
| `req_w`, `req_h` | The size **as authored**: `"content"`, `"50%"`, or a pixel count |
| `flex_grow` | Flex grow factor |
| `hidden`, `scrollable` | The entry's own flags. `hidden: false` does not mean visible: see `hidden_by` |
| `scroll` | `top`/`bottom`/`left`/`right` scrollable extents |

Alongside `widgets`, the reply carries `resolved_path` (the widget measured,
which `path` in the entries does not give for a name), `hidden_by` (the
ancestor that hides it, when one does; `s` is the active screen hidden by a
sleeping display) and, for an ambiguous name, `name_matches`.

`req_*` reports the authored form rather than the raw coord, because LVGL packs
`LV_SIZE_CONTENT` and percentages into the integer — printed raw they surface as
meaningless sentinels. A `req_h` of `content` or a nonzero `flex_grow` sitting
next to a computed `h` of `0` is the signature of a flex child collapsing in a
content-sized parent, which has no free space to distribute.

#### `get_const` — what value the renderer actually resolved

```bash
helix-screen ctl get_const color_picker_view cpv_track    # scoped lookup
helix-screen ctl get_const space_md                       # globals
helix-screen ctl get_const @color_picker_view             # dump every const in a scope
```

A scoped lookup falls back to `globals` when the name is not in the component's
own scope, mirroring how the renderer resolves an unqualified `#const`; the
`scope` field in the reply says which one answered. Consts registered from C++
can silently disagree with what XML resolves — `lv_xml_register_const()` is a
no-op when the name already exists in the scope, so a component's fallback
`<consts>` win unless the C++ side uses `lv_xml_update_const()`. This command
reads the resolved value, so it shows which one is really in effect.

### Screenshots & sample-data screens
| Command | Meaning |
|---------|---------|
| `screenshot [path] [--target W] [--stable]` | Capture a screenshot. With no path, a timestamped `.bmp` in the runtime dir; a path ending in `.png` is encoded as PNG (in-app, via lodepng). `--target` crops to a named widget's bounds; `--stable` polls until the pixels stop changing before capturing. The response reports the file actually written under `path`, plus `w`/`h` and `stable_frames` |
| `demo <name>` | Bring up a screen that can't be reached by navigation in mock mode |
| `open <overlay> [arg]` | Open an overlay through the call its screen makes. `open spool-editor external` is the external spool's editor; `open spool-editor <lane>` an AMS lane's. An unknown name lists the valid ones |

`demo` covers screens that only appear on a real printer event or configured
state, constructed with representative sample data and the real lifecycle:
`preflight-check`, `preflight-material`, `color-mismatch`, `runout-modal`,
`runout-switching` (the runout dialog while the printer switches to another toolhead, every
action disabled; pause the mock print first for the paused button row),
`runout-other-head` (the chooser for finishing a runout-paused print on another toolhead;
U1 mock with `HELIX_MOCK_U1_EMPTY_PORTS=0`, so the runout head cannot refeed),
`wifi-setup` and `wifi-setup-joined` (the K-Touch's first-run WiFi hint and its code, before and
after a phone joins the setup network), `lock-screen`,
`print-status`, `print-live` (starts the mock's sample print at 10x; `wait_for print_progress N`,
then `freeze`, holds it at a fixed point for a stable capture; the next `demo` command restores
the mock's previous speed), `print-tune`, `ams`, `camera`,
`ams-error-toast`, `volume-up` and `volume-down` (one press of a hardware volume key:
the volume steps and the volume HUD shows, then fades and saves the level 1.5 s later),
`type-mismatch-toast`, `type-mismatch-toast-model`, `type-mismatch-review`, `type-mismatch-review-custom`,
`action-prompt-worst`, `action-prompt-many`, `action-prompt-hex`, `action-prompt-zmod`,
`action-prompt-afc-cal`, `recovery-fault-afc`, `recovery-fault-hh` (the filament
fault: a dialog with AFC's position diagram, or a panel with all four of Happy Hare's recovery buttons),
`recovery-fault-u1-load` (a U1 head's failed load during a print, worded from its fault code;
`HELIX_MOCK_PRINTER=snapmaker_u1`),
`recovery-fault-hh-flowguard` (a FlowGuard clog with its trip reason and Clog Settings;
`HELIX_MOCK_AMS=hh`),
`recovery-fault-hub-blocked` (a tool change whose load the hub refuses, with the jog for the lane
in the hub; `HELIX_MOCK_AMS=afc HELIX_MOCK_AMS_STATE=hubjam`),
`spaghetti-detection`, `bed-check` (the modal a printer bed check raises when it stops a
print), `external-print-nozzle` (the nozzle-size question for a print another client started,
with a file sliced for 0.6 mm), `guided-load` and `guided-load-confirm` (the steps a stock load wizard leaves to
the screen, opened on the hand-push step or on the extrusion question), `manual-load` (the
manual load on the active nozzle, heating on the mock's heater, then the hand push).
`spaghetti-detection` fetches its camera still from the mock's unreachable webcam, so set
`HELIX_DEMO_SNAPSHOT_URL` to a JPEG URL to see the preview.
`ui-hang` blocks the UI thread for 100 seconds while every other thread runs on, to try what a frozen
screen still answers; `ctl` itself gets no answer until it ends.
`leds` opens the LED control overlay, `belt-tension` opens Belt Tension past its beta and
accelerometer gates, and `ams-loading-error` raises a filament loading error with long text.

`action-prompt-many` raises a Klipper `action:prompt` carrying seven material
presets, the case where the buttons cannot share one row and become a grid. The
`action-prompt-*` demos all need a live `action:prompt_begin`, so no sequence of
clicks reaches them in mock mode. `action-prompt-zmod` feeds the Z-Mod color
picker's own `// action:` lines (one text line, three groups of eight swatches, a
footer Cancel) through the app's `ActionPromptManager::process_line`, so it shows
what that printer's macro would. `action-prompt-afc-cal` does the same with
AFC_CALIBRATION's unit picker on a six-unit AFC.

`ams-error-toast` raises the two-line AMS error toast (message plus
`AmsError::suggestion`) using the longest suggestion any backend produces. The
mock AMS backend has no print gate, so no sequence of clicks reaches that
refusal — this is how the toast's layout gets checked on a 480x272 panel.

`type-mismatch-toast` raises the printer-type mismatch toast and its history row
through the session's `HardwareSetupPrompter`, for an AD5M Pro saved as stock and
detected as its ForgeX variant (the longest base name a variant entry has).
`type-mismatch-toast-model` shows the two-printers wording (K1 Max detected on an
AD5M Pro), and `type-mismatch-review` raises the variant toast and opens its review
modal; `type-mismatch-review-custom` opens it for a printer saved as Custom/Other. Detection never runs this check against a mock printer, so these are the only
way to see either.

### Diagnostics & lifecycle
| Command | Meaning |
|---------|---------|
| `wait_idle [--timeout N]` | Block until `UpdateQueue`, `HttpExecutor`, and `ThumbnailProcessor` are all quiet (default 10s), so a script can gate on real async work instead of a fixed `sleep` |
| `freeze` | Stop the moving parts for a reproducible capture: `lv_anim_delete_all()` plus `animations_enabled = 0`, pause every periodic `lv_timer` except two, and park the mock printer's simulation loop (see below). Returns `{"frozen": true, "timers_paused": N}` |
| `unfreeze` | Reverse `freeze`: resume exactly the timers it paused, re-enable animations. Returns `{"frozen": false, "timers_resumed": N}` |
| `resize <w> <h>` | Set the display resolution, the call the SDL driver makes on a window resize. The resize fan-out runs once the 250ms debounce settles; across a breakpoint or layout tier it rebuilds the views once no overlay, modal or keyboard is open (#1214). Returns `{"width": W, "height": H}` |
| `log [-n N]` | Tail the app's in-memory log ring buffer (default 50 lines). Printed as raw lines, so it pipes to `grep`. **Gated**: same diagnostic-upload switch as the bundle/crash pipes — refused with a JSON-RPC error in any build that may not ship diagnostics (see below) |
| `shutdown` | Ask the app to exit its main loop (`app_request_quit`), running the normal shutdown path |
| `reset` | Return to the home panel with no overlays or modals open. Returns `{"panel": "home", "overlays_popped": N, "modals_cleared": N, "toasts_cleared": N}` |

`log` reads the same ring buffer the debug bundle's `log_tail` uses — capacity
scales with the device's RAM and is overridable via `HELIX_LOG_RING_LINES`. It
means a scripted run can read the app's own log without redirecting stdout to a
file first. The ring is installed by `init_early()`, so on a short-lived instance
it still holds the Phase 2 config-load trail that runs before the full logger
exists (`LOGGING.md` § "Ring-Buffer Sink Lifecycle").

The gate: the log ring is the densest diagnostics surface the app holds, so `log`
is refused in any build that may not ship diagnostics
(prestonbrown/helixscreen#1410) — plain local `make` included, which is what a
dev desktop runs. The refusal is a **real JSON-RPC error** (`Handler error:
Diagnostic log RPC is disabled in this build`), so `ctl log` exits non-zero with
the message on stderr rather than printing anything to stdout. A rig deployed
via `make deploy-*` (or any build/run opted in with `HELIX_DIAGNOSTIC_UPLOADS=1`)
serves the ring normally; the switch and its default are
`docs/devel/ENVIRONMENT_VARIABLES.md` § `HELIX_DIAGNOSTIC_UPLOADS`. On a gated
build, read the log file instead — the tee recipe in
`docs/devel/LOGGING.md` § "Console sink" is the substitute for scripted runs.

#### `reset` — a cheap alternative to rebooting between tests

Booting `helix-screen` costs about two seconds, so a full test corpus shares
one instance (`tests/ui/conftest.py`'s session-scoped `helix_app` fixture) and
resets it between tests instead of restarting it. `reset` pops every overlay
off the navigation stack, dismisses every modal, dismisses every toast, and
switches the base panel to `home` — all through the same live-safe paths the
UI itself uses (`NavigationManager::go_back()`, `Modal::hide()`,
`ToastManager::hide()`), never the synchronous, teardown-only
`ModalStack::clear()` (its only other caller is `Application::shutdown()`,
where deleting everything synchronously is fine because nothing else is
running).

`overlays_popped` and `modals_cleared` are exact counts. The overlay count is
sampled once before any popping starts — rereading it mid-loop wouldn't
reflect anything, since `go_back()` defers its actual work to the next
`UpdateQueue` tick even when called from the UI thread. The modal count is
re-checked per iteration instead, since `Modal::hide()`'s own bookkeeping
(marking the entry "exiting") *is* synchronous — only the widget deletion is
deferred. Both loops are capped (overlays at 32, modals at 16): a stack that
will not drain is a bug, and looping unboundedly on the UI thread would turn
it into a hang instead of a report. Hitting either cap logs a `spdlog::warn`
so it doesn't pass silently as "reset just didn't have much to do."

`toasts_cleared` is 0 or 1 — "were there any" — not an exact count.
`ToastManager` exposes a dismiss-all (`hide()`) but its visible-toast counter
is private, and adding a public accessor was out of scope for this change; a
real count is a follow-up for whichever future `toasts` command Tier 2 adds.

`reset()` does not touch mock printer/backend state (`scenario`, subject
values set via `set`) — only navigation, modals, and toasts. A test that
leaves the mock in a particular scenario still needs to clean that up itself
(e.g. in a `try/finally`, so a scenario doesn't leak into whichever test runs
next in a shared session regardless of how the current one exits).

**`reset` itself is asynchronous — pair it with `wait_idle`.** As noted above,
`overlays_popped` counts `go_back()` *calls*, each of which only enqueues its
pop onto the next `UpdateQueue` tick; the RPC returns as soon as those calls
are issued, not once the pops have actually landed. Calling `reset()` and
immediately trusting the screen is at `home` with no overlays is exactly the
race `wait_idle()` exists to close — `tests/ui/conftest.py`'s autouse fixture
does `reset(); wait_idle()` as a pair for this reason, not `reset()` alone.

From the one-shot client, `quit` and `exit` are accepted as aliases for
`shutdown`. **In the REPL they are not** — there, `quit`/`exit`/Ctrl-D leave the
REPL and `shutdown` stops the app, which is the only reading that keeps both
meanings available.

#### `wait_idle` — what it can and cannot see

`wait_idle` polls three counters from the transport thread: `UpdateQueue` pending
work (including anything buffered by a `ScopedFreeze` held internally),
`HttpExecutor` in-flight items on both lanes, and `ThumbnailProcessor`
pending tasks (its worker pool prescaling a card thumbnail, independent of
either HTTP lane). It returns once all three read zero on two consecutive
samples (a single zero reading can land in the gap between one callback
finishing and the next being enqueued by the work it just completed). A
timeout names the nonzero counter(s) rather than just saying time ran out.

**Animations are deliberately not one of the counters.** An earlier version of
this design also counted `lv_anim_count_running()`, but a real UI has
legitimately perpetual animations, so "zero animations running" is not a
reachable idle state in general — it is a property of one screen in one
settings configuration, not of the app having finished its work. Concretely:
`print_file_detail`'s loading spinner lives inside the eagerly-built
`print_select_panel`, so its animations run from boot onward regardless of
which screen is displayed — counting them made `wait_idle` succeed only when
the `animations_enabled` setting happened to be off. Animation-driven pixel
churn is covered instead by the frame-hash screenshot gate, which measures
whether pixels actually stopped changing rather than inferring it from a
counter. (Separately, that spinner burning three animation timers forever
while invisible is a real, still-open performance defect, independent of the
`wait_idle` contract — see the design spec's "Determinism model" for two
attempted fixes, both reverted, and why.)

It is **best-effort by design**, not a hard guarantee: the enumeration surface is
large and grows. Known gaps:

| Source | Where | Note |
|---|---|---|
| LVGL async list (`run_next_tick`, raw `lv_async_call`) | `panel_widget_manager.cpp` (home-panel widget-gate rebuild), `ui_nav_manager.cpp` (overlay-close), every `run_next_tick` caller | LVGL exposes only call/cancel — no count API |
| GCode geometry build | `gcode_viewer_state.h` (`build_thread_`) | Same |
| GCode layer/streaming | `gcode_layer_renderer.h`, `gcode_streaming_controller.h` | Same |
| Mock backends | `moonraker_client_mock_temperature.cpp` (`simulation_thread_`), `moonraker_client_mock.cpp` (3 timers), `moonraker_client_mock_print.cpp` (2 timers), `ams_backend_mock.cpp` (6 threads), `wifi_backend_mock.cpp` (2) | Mock mode **adds** nondeterminism |
| Deferred deletion | `safe_delete_deferred` / `lv_obj_delete_async` / `safe_clean_children` sites | Escapes the queue by design — `pending == 0` does not mean the old subtree is gone |

#### `freeze` / `unfreeze` — the other half of determinism

`freeze` pairs with `wait_idle` for screenshot-quality stability: `wait_idle`
waits for async work to *land*, `freeze` stops the moving parts so a captured
frame doesn't change again a moment later. It combines four things:

- `lv_anim_delete_all()` — stop animations already running.
- Flipping the existing `animations_enabled` **subject** to `0` to prevent new
  animations from starting (honored at ~51 call sites) — but **not** via
  `DisplaySettingsManager::set_animations_enabled()`. That setter calls
  `Config::save()` on every call, so going through it would persist the
  change to `settings.json` on every `freeze` and write it back on every
  `unfreeze`. `freeze` is a transient test-mode toggle; a `--remote` dev
  instance killed or crashed between the two would otherwise leave a real
  user's config with animations permanently disabled — automated tests never
  see this because `--test` uses `settings-test.json`. The handler instead
  reads and writes `DisplaySettingsManager::subject_animations_enabled()`
  directly (an accessor already public and already used by several widgets to
  observe this setting), and remembers the real pre-freeze value so `unfreeze`
  restores it exactly rather than assuming "on".
- Pausing every periodic `lv_timer` one at a time via `lv_timer_pause()`,
  **with a two-entry skip list**.
- Parking the mock printer's simulation loop, on a `--test` run. That loop is
  its own `std::thread` (`MoonrakerClientMock::temperature_simulation_loop`),
  not an `lv_timer`, so the timer pass never reaches it. It dispatches a full
  status snapshot every second, and `PrinterState` applies any field that
  differs from the subject's own value — so while it runs, a subject a caller
  wrote with `ctl set` is overwritten within a second, and a card whose
  visibility derives from printer state flips back under a "frozen" screen.
  `unfreeze` resumes it. A run against a real printer has no mock to park, and
  the machine keeps reporting whatever it is doing.

**The skip list, and why a global `lv_timer_enable(false)` cannot be used
instead:** `UpdateQueue`'s processor is itself an `lv_timer`
(`include/core/update_queue.h`), and `RemoteControlServer::execute_on_ui_thread`
dispatches every handler — including `unfreeze` itself — through
`helix::ui::queue_update()`. A global timer disable stops that processor along
with everything else, so the very next command blocks for the 10s UI-thread
timeout and throws. `freeze` would brick the control channel it arrived on.
Two timers are therefore left running by identity:

1. `UpdateQueue`'s own timer (exposed via a `timer()` accessor), or the
   control server can never dispatch another command, `unfreeze` included.
2. The display refresh timer (`lv_display_get_refr_timer()`), or nothing
   renders and a frame-hash screenshot gate never observes a new frame.

`unfreeze` resumes exactly the set of timers `freeze` paused — tracked as a
`std::vector<lv_timer_t*>` on the server — and restores `animations_enabled`
to its captured pre-freeze value (not unconditionally "on"). A timer
legitimately deleted while frozen (e.g. panel teardown) is skipped rather than
dereferenced: `unfreeze` walks the live timer list to confirm each tracked
pointer still exists before resuming it.

Both ends are idempotent: a `freeze` while already frozen returns the existing
`timers_paused` count rather than re-scanning (every timer would already read
paused, so a naive re-scan would track none of them and orphan the original
set); an `unfreeze` with no prior `freeze` is a no-op returning
`timers_resumed: 0`, so a defensive `try/finally: unfreeze()` never needs to
guard whether `freeze` actually ran first.

**Issue `freeze` from a settled screen, not mid-transition.**
`lv_anim_delete_all()` fires each animation's `deleted_cb`, not its
`completed_cb` — and overlay teardown (`NavigationManager::overlay_slide_out_complete_cb`,
`ui_nav_transitions.cpp`) is wired to `completed_cb`, since that's what marks the
close as genuinely finished rather than merely interrupted. Freezing while an
overlay's close animation is still in flight therefore deletes the animation
without ever running its completion logic, stranding the overlay: never
popped, its close callback never invoked. Not reachable from this harness's
own automated tests (they force `animations_enabled=0` before boot, so overlay
transitions never animate to begin with — see "Golden corpus scope" in
`UI_TESTING.md`), but real for a `--remote` dev instance with animations left
on. Wait for a transition to finish (or don't fight it — freeze right after a
`navigate`/`click` rather than while one is still resolving) before freezing.

See "Golden corpus scope" in `UI_TESTING.md` for the full determinism
rationale.

#### `screenshot --stable` / `--target` — the frame-hash gate

`wait_idle` and `freeze` are both best-effort: neither one can see raw
`lv_async_call` work, the gcode-viewer and per-object thumbnail render
threads, or the mock backends' own threads (see the gap table above).
`--stable` is the black-box
backstop — it hashes the actual captured pixels (FNV-1a over the composited
RGBA buffer) and polls, at most 180 samples at least 16ms apart (about 3 to 9s), until three
consecutive frames hash identically. It throws rather than returning a
possibly-mid-repaint frame if the screen never settles in that window, naming
the likely fix:

```
Screen never stabilized: no 3 identical consecutive frames in 180 samples. Try `freeze` first.
```

`--stable` measures pixels, not timers — it complements `freeze` (which stops
the *known* movers) rather than replacing it. The common pattern is both
together: `freeze` first to kill animations and pause timers, then
`screenshot --stable` to also rule out whatever `freeze` doesn't enumerate.

`--target <widget>` crops the capture to that widget's bounding box instead of
the whole screen, clamped to the captured buffer (a widget can extend past the
screen edge). It is a widget target like any other, so it resolves inside the
working directory — `cd` to a card and `screenshot --target` a name within it
means the name inside that card, not the first one on screen. This is what keeps a golden corpus maintainable: a widget-scoped
golden only changes when that widget's own pixels change, instead of going red
every time anything else on screen moves. The crop's `w`/`h` in the response
match `geom <widget>`'s reported `w`/`h` exactly.

Internally, the server exposes this as three C++ pieces so capture and
encoding are independent: `helix::capture_frame(CapturedFrame&, lv_obj_t*
crop_to = nullptr)` (snapshot + top-layer composite + optional crop, no disk
I/O), `helix::frame_hash(const CapturedFrame&)` (the FNV-1a hash the stability
loop compares), and `helix::write_frame(const CapturedFrame&, out_path)`
(encode + write). `save_screenshot()` — still the entry point its three
`application.cpp` callers use (SIGUSR1, the 'S' key, the auto-screenshot loop
handler) — is now a thin wrapper over the two.

### Subjects & scenarios
| Command | Meaning |
|---------|---------|
| `get <subject>` / `set <subject> <value>` | Read / write a bound subject |
| `list_subjects` | List all registered subjects |
| `wait_for <subject> <value> [--timeout N]` | Block until a subject matches |
| `scenario <name>` / `list_scenarios` | Apply / list mock scenarios |

## Lab smoke: a read-only walk of a running instance

`scripts/lab-smoke.sh <socket>` walks one running instance and records a verdict per screen,
for a rig or a lab printer where nobody should be sending commands.

```bash
scripts/lab-smoke.sh --out /tmp/smoke -- /tmp/helix-mytree.sock   # --bin <helix-screen> overrides the client
```

It visits `home`, `controls`, `filament`, `settings`, `advanced` and `print-select`, then opens
the overlays behind the Controls, Advanced and Settings rows (motion, temperatures, bed mesh,
cooling, calibration, display, appearance, touch input, sound). It first waits, up to `LAB_READY_WAIT` seconds (30), for `status` to read the printer connected and Klipper ready: the app reports Klipper in shutdown until Moonraker's first answer seeds it, which a slow Moonraker gives seconds after the connection is up. Per screen it checks that `current`
reports the expected panel, that `ls` lists widgets, and that a PNG was written. `summary.tsv` in
the output directory holds screen, verdict and reason. An overlay whose opener this device hides
(the Sound row on a printer with no speaker, a probe row with no probe) is SKIP with that reason,
read back through `state`, because the app gates a row on a capability by hiding it; an opener
absent from the tree, or a visible one whose click is refused or opens nothing, is FAIL. Exit 0
means every screen passed or was skipped, 1 a screen
failed (the first is named on stderr, the walk continues), 2 no ctl server answered or a bad
argument, 3 a printer that is not idle, 4 a foreign modal, 64 a refused verb.

A dismissed modal can carry a printer-side action, and `reset` dismisses modals, so the walk
runs only on an idle printer, judged by two sources that must both read `standby`, `complete`,
`cancelled` or `error`: the app (`get print_state`) and Klipper through Moonraker
(`print_stats.state`, one curl GET of `/printer/objects/query?print_stats=state`). The app's value
can be stale, so a disagreement (say the app reads `complete` while Moonraker reads `printing`)
refuses the walk and names both values. Both are read before the walk, at the start of every step,
before every click and before every reset; an unreadable value counts as not idle (exit 3).

The Moonraker check is required. The URL comes from `--moonraker http://HOST:7125`, else from the
`settings.json` in `$HELIX_CONFIG_DIR` (default `~/helixscreen/config`) when it names exactly one
`moonraker_host`. With neither, the script refuses to run (exit 2). A `--test` mock has no
Moonraker, so a mock run needs a stub one behind `--moonraker`. Before each reset it also checks
that the frontmost layer is still the screen the walk put up; a modal it did not open stops the
walk with exit 4 and is left in place.

It is read-only in code, not by convention: every call goes through `lab_ctl`, which refuses any
verb outside `LAB_ALLOWED_VERBS` before the client runs, and permits `click` only on the
overlay-opener names in `LAB_ALLOWED_CLICKS`. `lab-smoke.sh --check-verb <verb> [target]` asks
the allowlist without an instance. Run it on the machine that owns the socket; the target needs a
dev-feature build, so the run verifies that build, not the packaged one.

Not yet built (#1910): deploying a build to each lab printer under a `device:<printer>` claim,
restoring the previous build, RSS comparison against the telemetry `/performance` p95, and a
policy for which printers may run unattended.

## Interactive REPL

`helix-screen repl` (or `helix-screen ctl` with no command) opens an interactive
session with line editing, persistent history, and Tab completion (over commands,
subject names, panels, and scenarios). It reconnects per command, so it survives
the app restarting mid-session — handy while iterating on XML with hot reload.

The prompt is a **live breadcrumb of the navigation stack plus the working
directory**, so you always know where you are and what a bare name will resolve
against. `pwd` (`current`) spells both out, `ls` lists what is here:

```text
$ helix-screen repl
helix-screen control REPL — type 'help' for commands, Tab for completion, Ctrl-D to quit

> navigate controls
controls > ls
  click   btn_motion btn_nozzle_temp btn_extrusion btn_fan btn_bed_mesh ...
  (42 widgets — `ls` shows all; @path targets any one)
controls > click btn_motion            # opens the overlay; cwd follows it
controls / motion_panel_0 > cd jog_grid
controls / motion_panel_0 / jog_grid > set_value jog_distance 10
controls / motion_panel_0 / jog_grid > cd ..
controls / motion_panel_0 > pwd
  panel:   controls
  overlays: [motion_panel_0]
  cwd:     s/motion_panel_0  (active root)
controls / motion_panel_0 > cd ..      # at the root, up pops the overlay
controls > quit
```

Tab completion covers commands, subject names, panels and scenarios — and, for
any command that takes a target (`cd`, `ls`, `click`, `focus`, `text`,
`set_text`, `state`, `geom`, `set_value`, `scroll`, `resolve`), the **widget
names in the current cwd**.
Those are re-read on every keypress rather than cached: the tree changes under
the REPL constantly, and a cache would offer widgets that have left the screen.

Every command from the tables above works at the prompt. A handful are
REPL-only:

| Command | Meaning |
|---------|---------|
| `cd` | The working directory only persists within a session (one-shot uses `-C`) |
| `help` | Show the in-REPL command summary |
| `refresh` | Reload the Tab-completion caches (subjects/scenarios/panels) after state changes |
| `quit`, `exit`, `Ctrl-D` | Leave the REPL |

## Bringing up a panel or overlay (replaces `-p`)

> Note: `cd <widget>` used to be a way to *reach* an overlay — it clicked the
> widget. It no longer does anything to the UI; use `click` for that.

| Old | New |
|-----|-----|
| `helix-screen --test -p motion` | boot `--test --remote`, then `helix-screen ctl navigate controls; helix-screen ctl click btn_motion` |
| `helix-screen --test -p settings` | `helix-screen ctl navigate settings` |
| `helix-screen --test -p print-status` | `helix-screen ctl demo print-status` |
| `HELIX_SSAO=0 helix-screen --test -p bed-mesh` | `HELIX_SSAO=0 helix-screen --test --remote &` then `helix-screen ctl navigate controls; helix-screen ctl click btn_bed_mesh` |

Environment variables that used to pair with `-p` (`INPUT_SHAPER_AUTO_START`,
`SCREWS_AUTO_START`, `HELIX_MOCK_DRYER_SPEED`, `HELIX_GCODE_STREAMING`, …) still
apply — set them on the launch, then navigate to the panel with the client.

The exact navigation recipe for each documentation screen lives in
`scripts/screenshot-recipes.sh` (the single source of truth), used by both
`scripts/screenshot.sh` (single shot) and `make doc-screenshots` (every doc image, from `docs/images/doc-screenshots.yml`).

## Screenshots

`scripts/screenshot.sh` drives the client end to end — it boots a fresh
instance on a private socket, runs the recipe for the requested screen,
captures, and tears the instance down:

```bash
./scripts/screenshot.sh helix-screen motion motion --test      # an overlay
./scripts/screenshot.sh helix-screen zoffset zoffset --test     # a calibration screen
./scripts/screenshot.sh helix-screen preflight preflight-check --test  # a sample-data modal
./scripts/screenshot.sh helix-screen tiny-home home --test -s 480x320  # a size variant
```

See `scripts/screenshot-recipes.sh` for every recognized token.

## Architecture

- **Server** — `src/remote/remote_control_server.cpp`: transport-agnostic
  JSON-RPC dispatch. Runs handlers on the LVGL main thread via the update queue
  + a promise so widget operations execute on the UI thread.
- **Transports** — `IRemoteTransport` (`include/remote_transport.h`) with a
  shared accept loop in `src/remote/socket_server_base.cpp`; two backends:
  `unix_socket_transport.cpp` (default) and `http_transport.cpp` (minimal
  self-contained HTTP/1.1, no libhv HttpServer dependency).
- **Locators & target resolution** — `src/remote/widget_resolution.cpp`
  (`include/widget_resolution.h`): `path_of()` / `path_segment_for()` emit a
  locator, `resolve_path()` reads one back, `parse_indexed_name()` splits a
  `name[k]` token, `resolve_actionable()` decides what a click lands on. Split
  out of the server because `mk/tests.mk` excludes `remote_control_server.o`
  from the test link (it drags in the transports and the toast manager), and
  this is where the interesting mistakes live — see
  `tests/unit/test_remote_target_resolution.cpp`.
- **Client** — `src/remote/remote_client.cpp` (`helix::remote_client_main`,
  dispatched from `src/main.cpp` on the `ctl`/`repl` subcommand). Bundles
  `lib/linenoise` for the REPL. No standalone binary. Owns the working
  directory: a path string, sent as `scope` and re-resolved server-side on every
  command. Never a cached `lv_obj_t*` — that would be a use-after-free the first
  time an overlay closed or hot reload rebuilt the panel underneath it.
- **Sample-data screens** — `helix::show_demo_overlay()` in
  `src/application/application.cpp`.
- **Compile gate** — the whole subsystem is filtered out of the build unless
  `ENABLE_REMOTE_CONTROL=yes` (`Makefile`), which is the default everywhere
  except a production packaging build (`HELIX_PACKAGING=1`); the
  `HELIX_ENABLE_REMOTE_CONTROL` define guards the server start/stop, the demo
  bringup, and the `ctl`/`repl` dispatch in `main.cpp`.
