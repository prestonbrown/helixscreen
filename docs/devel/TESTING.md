# Testing Infrastructure

## Quick Start

```bash
make test              # Build tests (does not run)
make t F='[tag]'       # Build, then run one tag or case
make unit-sweep        # Run unit tests in parallel (~4-8x faster)
make full-test-run     # unit-sweep plus the bats shell suite
make test-fast         # Skip [slow] tests
make test-serial       # Sequential (for debugging)
make test-all          # Everything including [slow]

# Run specific tests
./build/bin/helix-tests "[connection]" "~[.]"
```

**⚠️ Always use `"~[.]"` when running by tag** to exclude hidden tests that may hang.

---

## Test Tag System

Tests are tagged by **feature/importance**, not layer/speed. This enables running all tests for a feature during development and identifying critical tests.

### Importance Tags

| Tag | Purpose |
|-----|---------|
| `[core]` | Critical tests - if these fail, the app is fundamentally broken |
| `[slow]` | Tests with network/timing - excluded from `unit-sweep` |
| `[eventloop]` | Uses `hv::EventLoop` - very slow, always paired with `[slow]` |
| `[serial]` | A `[slow]` test that fails when it shares the box with other `[slow]` shards - `test-all` and `test-slow` run it alone, after the sharded tier. Add it only for a failure seen sharded and not serially |

The binary counts them: `./build/bin/helix-tests --list-tags` prints every tag with its number of test cases, and `./build/bin/helix-tests "[core]" --list-tests | tail -2` gives one tag's total. Each case can have multiple SECTIONs expanding the actual test paths.

### Feature Tags

| Tag | Purpose |
|-----|---------|
| `[ui]` | Theme, icons, widgets, panels |
| `[gcode]` | G-code parsing, streaming, geometry |
| `[ams]` | AMS/MMU backends |
| `[print]` | Print workflow: start, pause, cancel, progress |
| `[state]` | PrinterState singleton, LVGL subjects, observers - drive state via `tests/test_helpers/print_state_test_drivers.h` (see "Test Fixtures") |
| `[filament]` | Spoolman, filament sensors |
| `[application]` | Application lifecycle |
| `[config]` | Configuration loading, validation |
| `[printer]` | Printer detection, capabilities, hardware |
| `[assets]` | Thumbnail extraction |
| `[wizard]` | Setup wizard flow |
| `[history]` | Print/notification history |
| `[network]` | WiFi, Ethernet management |
| `[api]` | Moonraker API infrastructure |
| `[connection]` | WebSocket connection lifecycle, retry logic |
| `[calibration]` | Bed mesh, input shaper, QGL, Z-tilt |
| `[predictor]` | Pre-print time estimation |

### Sub-Tags

| Tag | Parent | Purpose |
|-----|--------|---------|
| `[afc]` | `[ams]` | AFC (Armored Filament Changer) backend |
| `[valgace]` | `[ams]` | Valgace AMS backend |
| `[ui_theme]` | `[ui]` | Theme colors, fonts |
| `[ui_icon]` | `[ui]` | Icon rendering |
| `[navigation]` | `[ui]` | Panel switching |

### Hidden Tags (Excluded by Default)

- `[.integration]` - Requires full environment
- `[.slow]` - Long-running and hidden; prefer `[slow]` for a new test
- `[.disabled]` - Temporarily disabled

Run `./build/bin/helix-tests "[.]" --list-tests` to see all hidden tests.

---

## Core Tests (Must Pass)

These validate fundamental functionality:

**PrinterState** (`test_printer_state.cpp`): Singleton instance, persistence, subject addresses, observer notifications

**Navigation** (`test_navigation.cpp`): Initialization, panel switching, invalid panel handling, all panels accessible

**Config** (`test_config.cpp`): get() for string/int values, missing key handling, defaults

**Print Start** (`test_print_start_collector.cpp`): PRINT_START marker, completion marker, homing/heating phase detection

**UI** (`test_temp_graph.cpp`, `test_temp_graph_controller.cpp`, `test_temp_graph_overlay.cpp`, `test_temp_graph_scaling.cpp`, `test_panel_widget_temp_graph.cpp`): Graph create/destroy

---

## Make Targets

### By Speed/Scope

| Target | Behavior |
|--------|----------|
| `make unit-sweep` | Parallel, excludes `[slow]` and hidden |
| `make test-fast` | Same as unit-sweep |
| `make full-test-run` | `unit-sweep` plus the bats shell suite |
| `make test-run` | Runs nothing: prints which target fits and exits non-zero |
| `make test-all` | Fast tests in `NPROCS` shards, then `[slow]` in `SLOW_SHARDS` (16) shards in `SLOW_ORDER` (fixed-seed shuffle), then `[slow][serial]` alone |
| `make test-slow` | Only `[slow]`: the same two slow tiers as `test-all` |
| `make test-eventloop` | Only `[eventloop]` tests (5-10 min) |
| `make test-serial` | Sequential for debugging |
| `make test-verbose` | Sequential with timing |

### By Feature

Run one area by its tag: `make t F='[ams]'` (also `[core]`, `[connection]`, `[state]`,
`[print]`, `[gcode]`, `[api]`, `[network]`, `[calibration]`, `[filament]`, `[security]`).
`make test-ui` runs `[navigation],[theme],[wizard]`.

### Sanitizers

| Target | Purpose |
|--------|---------|
| `make test-asan` | AddressSanitizer (memory leaks, use-after-free, overflows) |
| `make test-tsan` | ThreadSanitizer (data races, deadlocks) |
| `make test-asan-one TEST="[tag]"` | Run specific test with ASAN |
| `make test-tsan-one TEST="[tag]"` | Run specific test with TSAN |

Sanitizers add ~2-5x overhead. Use for debugging, not regular runs.

Not a Catch2 target: `make test-xml` builds and runs the separate helix-xml engine
suite (CMake + Unity). See [helix-xml Engine Tests](#helix-xml-engine-tests-separate-suite).

---

## Parallel Execution

Tests run in parallel in shards, each a separate process with its own LVGL instance. A sweep
in declaration order splits by measured time: `scripts/shard_plan.py` places whole test files
(by their `-#` filename tag) heaviest first on the least-loaded shard, from the case times in
`tests/shard_weights.tsv`, and checks through the binary that the shards hold every selected
case once. Catch2's own `--shard-count` splits by case count, and the sweep's wall time is then
its heaviest run of files. CI's unit legs run the plan land-gate's full `CI_SHARDS` sweep
runs; a selected gate sweep plans only the cases it selected.

Only a sweep of at most `SHARD_PLAN_MAX` shards (default `nproc`, never below `CI_SHARDS`, so
land-gate's sweep matches CI's composition on any host) is planned. With more shards
than cores the shards queue for the CPU and the slowest no longer sets the wall time, so the plan's
listing (about 6 s at 96 shards) only adds to it: the local sweep's three shards per core split by
position, and land-gate's `CI_SHARDS` sweep is planned.

```bash
# What a planned sweep (NPROCS shards, at most SHARD_PLAN_MAX) does internally:
python3 scripts/shard_plan.py plan --bin ./build/bin/helix-tests --weights tests/shard_weights.tsv \
    --shards $NPROCS --out "$dir/plan" -- "~[.] ~[slow]"
for i in $(seq 0 $((NPROCS-1))); do
    ./build/bin/helix-tests -# --input-file "$dir/plan/$i.txt" &
done
wait
```

`SHARD_PLAN=0` splits by position instead. `make shard-weights` rewrites the weights (on a
quiet zeus); until then a new case costs the default weight, which degrades the balance and
never drops the case.

| Machine | Serial | Parallel | Speedup |
|---------|--------|----------|---------|
| 4 cores | ~100s | ~30s | ~3.5x |
| 8 cores | ~100s | ~18s | ~6x |
| 14 cores | ~100s | ~12s | ~9x |

Use `make test-serial` when debugging failures or reading output.

### When a shard fails, crashes, or times out

The harness diagnoses it for you instead of leaving you to re-run by hand
(`scripts/triage_shard.sh`, called from `diagnose_shards` in `mk/tests.mk`).
For each suspect shard it names the failing case(s) and re-runs them, cheapest
first, stopping at the first way that fails:

| Stage | What runs |
|-------|-----------|
| `alone` | only the failing case(s), via `--input-file` |
| `alone-pinned` | the same on one CPU (`taskset -c N`) |
| `composition` | the whole shard again: same filter, order flags, `--shard-count`/`--shard-index`, or the shard's plan file |
| `composition-pinned` | the whole shard on one CPU |

```
── shard diagnostics ──
logs preserved: /tmp/helix-shards-TINI6P

shard 95
  ran 194 test case(s) -> /tmp/helix-shards-TINI6P/95.tests (build/bin/helix-tests --input-file replays it)
  failing assertion(s): tests/unit/test_widget_content_fits.cpp:858
  failing case(s) -> /tmp/helix-shards-TINI6P/95.failed:
    "firmware_restart tile fits its cell"
  shard repro: build/bin/helix-tests '~[.] ~[slow]' --shard-count 96 --shard-index 95
  alone: failed 0/3
  alone-pinned: failed 0/3
  composition: failed 3/3
  verdict: fails only in shard composition: order dependence or state leaked by an earlier case
  repro: build/bin/helix-tests '~[.] ~[slow]' --shard-count 96 --shard-index 95
```

| Verdict | Means |
|---------|-------|
| `fails alone` | a real bug in the case or the code it covers |
| `fails only pinned` | timing: the case needs a slow or contended CPU, which a loaded sweep is and an idle re-run is not |
| `fails only in shard composition` | order dependence or state an earlier case in the shard leaked; the printed command reproduces it |
| `did not reproduce` | not proof the diff is clean; raise `TRIAGE_RETRIES`/`TRIAGE_BUDGET` to sample harder |
| `crashed` | the shard's own exit status (`SHARD.exit` beside its log) says it died by a signal, or left with no failure in its log; the verdict names it even when no re-run repeats it |

- **A re-run on an idle machine is the one condition a timing flake never fails
  under**, which is why the pinned stages exist. Without `taskset` (macOS) they
  are skipped and the output says so.
- **Bounded.** `SHARD_RETRIES` (default 3) runs per stage, the shard budget per
  run (`TRIAGE_TIMEOUT`), twice that per shard (`TRIAGE_BUDGET`), and
  `TRIAGE_TOTAL_BUDGET` (default 900s, stretched with the shard budget) for
  every failed shard of the sweep together; a stage that would start past a
  budget is named as skipped. A run that hits the timeout is reported as
  timed out, never as a reproduction.
- **Stretched by the host's load.** A shard's budget is `SHARD_TIMEOUT` times
  the load other work puts on the host when the sweep starts (the one-minute
  average plus one, over the cores), at most twice. A shard that a busy host
  starves is slow, not hung, and the budget is for hangs. The sweep's first
  line and each shard header say the budget, and say when the cap applied.
  `scripts/shard_budget.sh`; tests in `tests/shell/test_shard_batching.bats`.
- **The pinned core** is the allowed CPU that sat idle longest over a short
  sample (`TRIAGE_CPU` overrides), and a pinned verdict names it with the load
  average it ran under.
- **Logs are kept** (`$SHARD_ARTIFACT_ROOT`, default `/tmp`) whenever anything
  goes wrong, and deleted only on a fully clean run. `<n>.log` is the shard's
  output, `<n>.tests` the test cases it ran, `<n>.failed` the failing ones,
  `<n>.<stage>.log` the re-run that reproduced it.
  Set `SHARD_ARTIFACT_ROOT=$(PWD)/build` in CI to collect them as artifacts.
- **A shard that dies with no `FAILED` marker** crashed *after* its assertions
  passed — a teardown or static-destructor fault. It is reported as a warning
  and does not fail the run; only the composition stages can re-run it. A
  shard split by measured time that ran fewer cases than its plan lists (one
  that died between cases prints no totals) fails the run, crash or not.

> **Shard numbers are not stable.** Adding or removing *any* test, or new
> weights, can move files between shards. A failure moving from shard 51 to
> shard 85 between runs is not evidence that your change caused it; the
> isolation re-run is.

### A red that goes away: `make flake-hunt`

The triage above sees only the shards the sweep cut, in declaration order. `make flake-hunt`
runs the fast tier in random order for six rounds (216 shards, a logged seed per round; Catch2
shuffles before it splits, so a seed picks both the order inside each shard and which cases
share a process), on the test host when one is set. It names every case that failed in some
rounds and passed in others, every case that failed in each, and every shard that died, each
with the command that runs its shard again: the same cases in the same order. The nightly runs
three rounds. `FLAKE_RUNS`, `FLAKE_SEED`, `FLAKE_SHARDS`, `FLAKE_AT_ONCE` and `FLAKE_FILTER`
override the defaults; `python3 scripts/flake_hunt.py --dry-run` prints the plan.

---

## Excluded Tests Breakdown

The default `make unit-sweep` uses filter `~[.] ~[slow]` to exclude tests that would slow down fast iteration. Here's what's excluded:

### Test Count Summary

These commands produce the counts, from the repo root:

```bash
ls tests/unit/test_*.cpp | wc -l                          # test files
./build/bin/helix-tests --list-tests | tail -2            # test cases in a default run: no hidden ones
./build/bin/helix-tests "[.]" --list-tests | tail -2      # hidden tests
./build/bin/helix-tests "[slow]~[.]" --list-tests | tail -2  # slow tests that make test-slow runs
```

A `[.slow]` test is both hidden and `[slow]`, so a bare `"[slow]"` filter counts it too.

### Hidden Tests `[.]`

Hidden tests never run automatically. They require explicit invocation, and the
`ui_xml/`-dependent ones must be run **from the repo root**. Full inventory and
per-file coverage notes: `HIDDEN_TESTS_TRACKER.md`.

| Category | Purpose |
|----------|---------|
| `[.xml_required]` | Subject-binding tests needing XML components |
| `[.ui_integration]` | Real widget tree built from `ui_xml/` |
| `[.slow]` | WiFiManager integration against the mock backend, 2-3s of simulated scan or connect per case |
| `[.]` (generic) | Security injection fixtures, galleries that write files, cost benchmarks |
| `[.benchmark]` / `[.memprobe]` / `[.integration]` | Timing, memory probe, timeout-callback deadlock check |

### Slow Tests `[slow]`

Slow tests are excluded from `unit-sweep` but can be run with `make test-slow`.

Rank the files by how many cases each tags:

```bash
grep -c '\[slow\]' tests/unit/*.cpp | sort -t: -k2 -nr | head -20
```

**When to add `[slow]`:**
- Test creates `hv::EventLoop` (network operations) - also add `[eventloop]`
- Test uses `std::this_thread::sleep_for()` for timing
- Test uses fixtures with network clients (e.g., `MoonrakerClientSecurityFixture`)
- Test takes >500ms to complete

**When to add `[eventloop]`:**
- Test creates `hv::EventLoop` for WebSocket operations
- Test requires real network connection/disconnection cycles
- ALWAYS add `[slow]` alongside `[eventloop]` - eventloop tests are inherently slow

### Running Excluded Tests

```bash
# Run slow tests only
make test-slow

# Run all tests (slow + fast, but not hidden)
make test-all

# Run specific hidden tests
./build/bin/helix-tests "[.][application][integration]"

# List all hidden tests
./build/bin/helix-tests "[.]" --list-tests

# List all slow tests
./build/bin/helix-tests "[slow]" --list-tests
```

---

## Test Timing Categories

Tests fall into three timing categories based on their execution characteristics. Understanding these helps plan CI/CD pipelines and local development workflows.

### Fast Tests (~27s parallel)

The majority of tests complete quickly and are suitable for rapid iteration during development.

```bash
make unit-sweep  # Default: runs fast tests in parallel shards
```

**Characteristics:**
- No network operations or event loops
- Pure logic, parsing, state management
- Typical test: <100ms

### Slow Non-EventLoop Tests

Tests marked `[slow]` that do NOT use `hv::EventLoop`. These are slow due to deliberate delays, database operations, or simulation work.

```bash
make test-slow   # Run only [slow] tagged tests
./build/bin/helix-tests "[slow]~[eventloop]~[.]" --list-tests | tail -2   # how many
```

**Why slow:**
- `std::this_thread::sleep_for()` for timing tests
- Database/history operations (SQLite)
- Mock print simulation with phase transitions

`grep -c '\[slow\]' tests/unit/*.cpp` ranks the files.

### EventLoop Tests (5-10 min total)

Tests using `hv::EventLoop` for real network operations. These are the slowest tests and are tagged with BOTH `[eventloop]` AND `[slow]`.

```bash
# How many
./build/bin/helix-tests "[eventloop]~[.]" --list-tests | tail -2

# Run eventloop tests specifically
./build/bin/helix-tests "[eventloop]" "~[.]"

# These are already excluded by make unit-sweep (via ~[slow])
```

**Why very slow:**
- Real WebSocket connection/disconnection cycles
- Network timeout waiting (1-5 seconds per test)
- Event loop startup/shutdown overhead
- Thread synchronization

**Important:** All `[eventloop]` tests MUST also be tagged `[slow]` to ensure they are excluded from `make unit-sweep`.

### Test Execution Matrix

| Command | Fast | Slow (non-eventloop) | EventLoop | Hidden |
|---------|:----:|:--------------------:|:---------:|:------:|
| `make unit-sweep` | Yes | No | No | No |
| `make test-fast` | Yes | No | No | No |
| `make test-slow` | No | Yes | Yes | No |
| `make test-all` | Yes | Yes | Yes | No |
| `[eventloop]` | No | No | Yes | No |

---

## Test Organization

```
tests/
├── catch_amalgamated.hpp/.cpp  # Catch2 v3 amalgamated
├── test_main.cpp               # Test runner entry
├── ui_test_utils.h/.cpp        # UI testing utilities
├── unit/                       # Unit tests (real LVGL)
│   ├── test_config.cpp
│   ├── test_gcode_parser.cpp
│   └── ...
├── mocks/                      # Mock implementations
│   ├── mock_websocket_server.{h,cpp}
│   ├── mock_mdns_discovery.h
│   └── mock_printer_state.h
├── test_helpers/               # Shared drivers (e.g. print_state_test_drivers.h)
├── shell/                      # bats suites
├── ui/                         # pytest + helix-screen ctl (UI_TESTING.md)
└── python/                     # Python tool tests
```

---

## helix-xml Engine Tests (separate suite)

Engine-level XML coverage does **not** live in `tests/`. `lib/helix-xml/` is our own MIT
fork of the XML engine and its own repo
([prestonbrown/helix-xml](https://github.com/prestonbrown/helix-xml)), so it carries a
standalone CMake + Unity suite under `lib/helix-xml/tests/`. `make test` never builds it -
`helix-tests` only reaches the engine through the app, so a submodule pointer bump that
regresses the parser is invisible to every Catch2 gate here.

The suite builds the engine against a **pinned upstream LVGL v9.6.0** pulled by CMake
`FetchContent`, not against our patched `lib/lvgl`. That is the point: the engine is a
library, and its tests must not depend on the consuming application.

### Running it

From this repo:

```bash
make test-xml                                        # configure + build + ctest
make test-xml HELIX_XML_CTEST_ARGS='-R test_expr'    # one executable
```

The build tree is `build/helix-xml-tests/`, outside the submodule. The **first** configure
clones LVGL (needs network, several minutes); every run after that is a no-op configure plus
a couple of seconds of ctest. `make test-xml` reports the real Unity case count rather than
ctest's executable count.

From a bare clone of the submodule, with no HelixScreen around it:

```bash
cmake -S tests -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Offline, point it at an LVGL checkout you already have:

```bash
cmake -S tests -B build -DLVGL_DIR=/path/to/lvgl
```

`LVGL_DIR` must be a **pristine** upstream checkout. Aiming it at HelixScreen's `lib/lvgl`
fails at configure time with an explanation: our `patches/*.patch` inject calls to app-side
symbols (`helix_crash_note_*`) that a standalone build cannot link. Do not unpatch the
submodule to work around it - the application needs those patches.

### Gates

`scripts/quality-checks.sh` runs the suite, but only when staged changes touch
`lib/helix-xml/` - in practice the pointer bump itself, which is exactly the change that
alters what the suite tests. It **never configures**: if build/helix-xml-tests/CMakeCache.txt
is missing it skips with an instruction to run `make test-xml` once by hand, so a multi-minute
LVGL fetch never fires from a commit hook. Once the build tree exists, a failing suite is a
hard failure like any other test gate.

The submodule has its own CI too (`.github/workflows/ci.yml` **inside** `lib/helix-xml/`, not
this repo's): a gcc + clang matrix, an ASAN/UBSAN job, and a conf-guards job that
compile-checks `LV_USE_XML=0`, `LV_USE_TRANSLATION=0` and `LV_USE_OBJ_NAME=0` to prove the
library's `#if` guards hold.

### What goes where

| Here, in Catch2 | There, in Unity |
|-----------------|-----------------|
| HelixScreen tooling built *around* XML: the hot reloader, the attribute validator, the card hit-test sweep | Parser, loader, component and widget registries, `<if>`/`<else>`, `<repeat>`, `subject_expr`, translation, styles, malformed input |
| Widget contracts our XML depends on: semantic-widget text forwarding, borrowed-subject snapshot/restore | Anything that would still be true with HelixScreen deleted |

Seventeen engine-level `tests/unit/test_xml_*.cpp` files migrated into the submodule and were
deleted here. What stayed: `test_xml_hot_reloader.cpp`, `test_xml_attribute_validator.cpp` and
`test_xml_card_hittest_sweep.cpp` (HelixScreen tooling, not the engine), plus two preserved
cases extracted into `test_ui_text_inline_content.cpp` (semantic-widget text forwarding) and
`test_xml_hot_reload_borrowed_subjects.cpp` (`snapshot_borrowed_subjects` /
`restore_borrowed_subjects`).

### Adding a test to the submodule suite

Drop a `.c` file in `lib/helix-xml/tests/cases/`. A CMake glob picks it up and it becomes its
own executable and its own ctest entry - no `CMakeLists.txt` edit (21 executables today).
Fixtures go in `tests/assets/`, reached through the `HELIX_TEST_ASSET_DIR` define rather than
the shell's cwd. Shared setup lives in `tests/helpers/` (`helix_test_env.h`,
`helix_test_pump.h`, `helix_log_capture.h`) and assertions in `helpers/xml_assert.h`. Test
code is compiled `-Wall -Wextra`; only the vendored engine and Unity sources get `-w`.

**Assertions are structural only.** There is no `ASSERT_WIDTH`, `ASSERT_POS` or
`ASSERT_TEXT_WIDTH` in `xml_assert.h`, and none may be added: `tests/lv_conf.h` picks a color
depth, default font, widget set and theme that no real device runs, so a geometry assertion
would encode the test config instead of the engine's behavior. Assert on tree shape, names,
child counts, label text, flags, states, and style properties the XML under test declared. To
prove a layout behavior, assert the property the XML set (`lv_obj_get_style_flex_flow`),
never the pixels that came out of it. There is no screenshot or pixel comparison anywhere in
the suite.

Remember the inverted submodule workflow: edit in place, commit and push **inside**
`lib/helix-xml/`, then commit the bumped pointer here. Never write a `patches/*.patch` for it.
See `HELIX_XML_FORK.md`.

---

## Writing Tests

### Test Fixtures

`HelixTestFixture` (`tests/helix_test_fixture.h`) is the base for every test fixture. Its ctor and dtor call `reset_all()` which drains the update queue, resets `SystemSettingsManager` language, and clears the modal stack. Use `TEST_CASE_METHOD(HelixTestFixture, ...)` for plain unit tests that mutate process-wide singletons so mutations don't leak to the next test.

`LVGLTestFixture` (`tests/lvgl_test_fixture.h`) inherits `HelixTestFixture` and adds a virtual-buffer headless display + test screen. Use it for tests that touch LVGL widgets.

`XMLTestFixture` (`tests/test_fixtures.h`) inherits `LVGLTestFixture` and owns per-instance `PrinterState`, `MoonrakerClient`, and `MoonrakerAPI` — no shared static state between tests. Reach for it whenever you need to exercise XML bindings. XML subjects register into LVGL's global scope; each test's `init_subjects(true)` overwrites prior entries with fresh pointers, and the destructor tears the screen down before deinitializing subjects to avoid dangling observer references.

**Driving print state in a test:** use `tests/test_helpers/print_state_test_drivers.h`, never a hand-written `print_state_enum` value. Consumers gate on the derived `print_lifecycle` subject, which is republished only inside `PrinterState::update_from_status()`; writing the raw enum subject by hand leaves the lifecycle stale, lifecycle consumers never re-gate, and the assertion fails as though the production guard were missing. `set_wire_state()` drives the real input path; `lifecycle_from_bools()` adapts suites that feed bool pairs. Hand-written enum writes are what broke ~90 assertions when the lifecycle migration landed.

### Catch2 v3 Basics

```cpp
#include "your_module.h"
#include "../catch_amalgamated.hpp"

using Catch::Approx;

TEST_CASE("Component - Feature", "[component][feature]") {
    SECTION("Scenario one") {
        REQUIRE(result == expected);
    }
    SECTION("Scenario two") {
        REQUIRE(value == Approx(3.14).epsilon(0.01));
    }
}
```

**Assertions:** `REQUIRE()` (stops on failure), `CHECK()` (continues), `REQUIRE_FALSE()`

**Skipping:** `if (!condition) { SKIP("Reason"); }`

**Logging:** `INFO("Parsed " << count << " items");`

### Adding New Tests

1. Create file in `tests/unit/test_<module>.cpp`
2. **Always add a feature tag** - What functional area?
3. **Add `[core]` if critical** - Would the app break without this?
4. **Add `[slow]` if >500ms** - Keeps fast iteration fast

```cpp
// Good: Feature + importance
TEST_CASE("PrinterState observer cleanup", "[core][state]")

// Good: Feature + speed
TEST_CASE("Connection retry 5s timeout", "[connection][slow]")

// Bad: No feature context
TEST_CASE("Some test", "[unit]")
```

The Makefile auto-discovers test files in `tests/unit/`.

---

## Mocking Infrastructure

### MoonrakerClientMock

```cpp
#include "moonraker_client_mock.h"

MoonrakerClientMock client(PrinterType::VORON_24);  // persona, optional speedup factor
client.connect(url, on_connected, on_disconnected); // fires on_connected after the connect delay
client.send_jsonrpc("printer.info", params);        // answered by the mock
```

`MoonrakerClientMock::set_connect_delay_ms()` shortens the pause connect() takes. The mock's full surface is in `include/moonraker_client_mock.h`.

### Available Mocks

- **MoonrakerClientMock:** WebSocket simulation (`include/moonraker_client_mock.h`)
- **mock_websocket_server** (`tests/mocks/mock_websocket_server.{h,cpp}`): WebSocket server stub
- **mock_mdns_discovery** / **mock_printer_state** (`tests/mocks/`): discovery and printer-state stubs

### Mock Drift Protection

Mock boundaries are guarded at build time by `[compile][drift]` tests in `tests/unit/test_interface_drift_*.cpp` (ethernet, USB, WiFi, performance source, `IMoonrakerAPI`, `helix::IMoonrakerClient`). Each test `static_assert`s that the mock derives from the corresponding interface and is not abstract, so adding a pure virtual to an interface without updating the mock (directly or via the concrete class it inherits from) fails the build. The Moonraker mocks still inherit the concrete classes; the narrow interfaces (`include/i_moonraker_api.h`, `include/i_moonraker_client.h`) enforce drift protection without a mock rewrite.

---

## UI Testing Utilities

The real API is the `UITest::` namespace in `tests/ui_test_utils.h`:

```cpp
#include "ui_test_utils.h"

UITest::init(screen);                      // Set up the test indev on a screen
lv_obj_t* w = UITest::find_by_name(root, "my_button");
UITest::click(w);                          // Simulate a click/touch on a widget
UITest::click_at(x, y);                    // Or at explicit coordinates
UITest::type_text(textarea, "hello");
UITest::wait_until([]{ return done; });    // Pump timers until a condition
UITest::cleanup();
```

See UI_TESTING.md for the full utility list.

---

## Gotchas

### LVGL Observer Auto-Notification

`lv_subject_add_observer()` immediately fires the callback with current value:

```cpp
lv_subject_add_observer(subject, callback, &count);
REQUIRE(count == 1);  // Fired immediately!

state.set_value(new_value);
REQUIRE(count == 2);  // Fired again on change
```

### Hidden Tests Hang

Always use `"~[.]"` when running by tag:

```bash
# ✅ Correct
./build/bin/helix-tests "[application]" "~[.]"

# ❌ May hang on hidden tests
./build/bin/helix-tests "[application]"
```

### Common Issues

| Issue | Solution |
|-------|----------|
| Catch2 header not found | Use `#include "../catch_amalgamated.hpp"` |
| Approx not found | Add `using Catch::Approx;` |
| Test won't link | Check .o files in Makefile test link command |
| LVGL undefined in integration | Use mocks, not real LVGL |

---

## Debugging

```bash
# Run specific test case
./build/bin/helix-tests "Test case name"

# List all tests matching tag
./build/bin/helix-tests --list-tests "[connection]"

# Verbose output
./build/bin/helix-tests -s -v high

# In debugger
lldb build/bin/helix-tests
(lldb) run "[gcode]"
```

## mutate-diff

The agent-facing rules (when to run it, how to scope it, what the verdicts mean) are in `tests/CLAUDE.md` § "Proving a test can fail". This section is the full manual.

### Choosing the base

The base is the nearest fork point among the refs this branch could have been cut
from - its configured upstream, then the release branches, then main - because
`main` alone is wrong on anything growing out of a maintenance branch. A branch
cut from `release/1.0` shares with main only where those two parted, so measured
against main it inherits everything `release/1.0` has done since as its own
change: dozens of foreign hunks, a build apiece, and verdicts about other
people's code. Those mostly come back `uncompilable`, which is correctly not a
kill, so a mis-scoped run has no symptom of its own - it just looks slow and
stubborn.

**Where a hunk's time goes, and how a run spends less of it.** A compiled hunk costs
one translation unit and a relink of `helix-tests` (seconds), then the scoped suite,
which is as slow as its slowest shard: a single heavy case decides it. So the filter
is cut into 4 Catch2 shards per process `--shards` allows at once (default 8),
started longest first by their baseline time as slots free up, and a detection in
any shard stops the rest. `--workers N` mutates N hunks at once, each in a reflink
copy of the tree beside it (`.<tree>.mutate-w<i>`, removed at the end) with its own
`build/` and binary, so no two mutants share a file and the tree you ran it in is
never mutated. It needs a standalone clone on btrfs, XFS or ZFS and says why when
it falls back to serial; `scripts/test-host-run.sh mutate` passes `--workers auto`.
Every make the run starts, and every shard or worker beside the first, draws from
the jobserver it inherits (the jobpool on the test host), so the workers never run
on top of the machine's budget. Verdicts are the same either way; only the order
they arrive in changes.

**A run is bounded, and any stop leaves the tree as it found it.**

- A run is sized to its change and its measured build, under a hard ceiling of 2 hours.
  Each run keeps in the checkout's build directory, as mutate-run-cost.json, its setup (run start to the
  first mutant starting, not counting time at the `--max-hunks` prompt) and, per kind of hunk
  (`catch2-filtered`, `catch2-whole`, `bats`, `pytest`, or a mix), the median wall seconds one
  worker spends on a judged hunk, each with when it was measured and with how many workers. A
  kind is kept once two of its hunks were judged. A hunk whose baseline was refused is not a
  sample, and a hunk is timed from when its baseline is in hand; a `[slow]` companion baseline
  is taken inside the first hunk that needs it, so it stays in that hunk's time. A run cut off
  before its first mutant keeps its setup as a lower bound, never below what was kept. The test
  host's mutate checkout keeps `build/` between runs, and a new checkout starts from a copy of
  another tree's, record included, so the printed age says how old the numbers are.
- Before it builds, a run prints `projection: ~Xm (setup ~Am + baselines ~Cm + N <kind> x Bs
  ..., over W workers; measured 3h ago)`: setup, the kept seconds of the per-filter baselines a
  pooled run still has to establish, and each kind's hunks shared among the workers. A kind with
  no recorded cost adds nothing and is named. A merge-path run whose projection exceeds the
  ceiling is refused (exit 2) only when every kind in it has a recorded cost: narrow it with
  `--only` or `--tests-for`, run it anyway under the cap with `--ignore-projection`, or pass
  `--release`. With no record it says so and runs. A projection past the `--max-minutes`
  actually passed prints one warning line. During the run, once enough hunks are judged, one
  line says when the measured pace passes the cap and about how many hunks will be left. A run
  split into serial groups projects and records nothing.
- `--max-minutes N` (default and maximum 120; `--release` lifts the ceiling, and
  only then does `0` mean none) caps the whole run, baseline included. At the
  cap the in-flight hunk is stopped and restored, and it and
  every hunk after it are listed `UNEXAMINED`: the run is `INCOMPLETE`, never
  `CLEAN`. Each filter's baseline time is kept in the
  checkout's build directory, as mutate-baseline-secs.json (a baseline the cap
  cut off as a lower bound), keyed on suite, filter and for catch2 `--shards`, and a baseline whose
  kept time exceeds what is left is not started: its hunks read `UNEXAMINED`
  (unjudged in a pool) at once. A refusal marks the entry and the next run
  measures it again, so one time taken under load costs one run. A large batch's
  whole-suite fallback therefore cannot spend the cap before any mutant runs.
- SIGINT, SIGTERM and SIGHUP all stop it the same way: every child (make and
  its compilers, `git apply`, the suites) runs in its own process group and is
  stopped and reaped first, then every mutated file is written back from the
  bytes captured at the start, then it exits `128+signo`. Ctrl-C and a plain
  `kill` are equally safe; only `kill -9` can strand a mutant. An inherited
  SIGHUP ignore (`nohup`) is kept.
- A run whose parent process exits stops before its next hunk instead of
  mutating a tree nobody is watching. `--allow-orphan` for a deliberate detach.

**Landing a fix mutates the fix, not the branch again.** A run that leaves
nothing unexamined (every mutatable hunk killed or declaration-only) records HEAD
as proven in `refs/notes/mutate-proven`, but only when all of these hold: its
base is the fork point or itself a proven commit, HEAD did not move during the
run, the tracked tree matches HEAD, and nothing untracked sits under `tests/`,
`src/` or `include/`. Commit before the run if you want it recorded. The next
run with no `--base` starts from the newest proven commit on the branch, and its
first line says so (`<- last commit proven by mutate-diff on this branch`). The
note carries the run's `NOT COVERED` paths and the next run reports them again,
so a delta run is as INCOMPLETE as the branch it continues. A delta that removes
or edits a line under `tests/` can undo the kills the proof rests on, so it falls
back to the fork point and prints why.

| Flag | Scope |
|------|-------|
| (none) | since the last proven commit, else the fork point |
| `--since <sha>` | since a commit you name; must be an ancestor of HEAD, and records nothing unless it is proven |
| `--whole-branch` | everything since the fork point, ignoring the record |
| `--base <ref>` | exactly `<ref>`, taken as given; records only if it is the fork point or proven |
| `--no-record` | run as usual, record nothing |

The record lives in the repo that ran the gate, so a run on the test host
(`scripts/test-host-run.sh mutate`) records there; pass `--since` explicitly to
carry a proof between machines.

### Verdicts

The verdicts are not interchangeable:

| Verdict | Means |
|---------|-------|
| `killed` | a test detects the change — the outcome you want |
| `killed (timeout)` | the mutant hung the suite at a limit derived from the baseline (`max(60s, 5x baseline)` of the same Catch2 shard, or `--timeout`) AND hung again when re-run at twice that limit. One stall alone is a machine under load, not a detection. The whole process group dies with each timeout |
| `SURVIVED` | the mutant ran and the suite stayed green: NO test detects it |
| `uncompilable` / `unreversible` | a mutant was attempted but no test ever judged it. Never a kill: a compiler error proves the code is load-bearing for the build, not that anything tests its behaviour |
| `skipped (declaration-only)` | every changed line of a C/C++ hunk is one of: a forward declaration (`class X;`, `enum class E : int;`), an access specifier or `friend class`, a `static_assert`, `#pragma once`, a class head with no `alignas` or base that is not changed between `class` and `struct`, or a member function or destructor declaration that is not `virtual` or `explicit` (changes to its signature, `const`, `noexcept` or `= delete` included, as long as `static`/`constexpr`/`inline` match the other side). Its revert can only fail to compile, so it is not built and never counts as a kill. Everything else is mutated: every `#include`, every data member, namespace-scope prototypes, aliases and externs, friend functions and operators, explicit specialisations and instantiations, initialisers, default arguments, inline bodies, enumerators, `#define`. `--no-skip-declarations` mutates them all |
| `UNEXAMINED` | the run stopped (`--max-minutes`, or its parent exited) before reaching this hunk, or its baseline was known not to fit in what was left |
| `NOT COVERED` | nothing here can mutate that file, so the gate did not look at it |

Every filter leaves `[slow]` cases out, so that a mutant costs what its fast
cases cost. A mutant green under its filter is then run once more against the
`[slow]` cases that filter leaves out, and a detection there reads `killed`
with the note `[only [slow] cases detected it]`. Only a survivor pays for them:
once per filter for their baseline, once per mutant for the run. When those
cases cannot judge, because their baseline is red or the filter leaves out no
`[slow]` case that exists, the run says so beside the baseline and the verdict
is what the filter gave.

What it mutates, and what pays for what:

| Path | Refresh per mutant | Suite |
|------|--------------------|-------|
| `src/`, `include/` | `make test-build` | `helix-tests` |
| `ui_xml/*.xml`, `assets/config/*.json` | none — the binary reads these off the tree at run time | `helix-tests` |
| `scripts/*.py`, and shell scripts anywhere outside `tests/` and `lib/` (`.sh`, `.bash`, or no extension with a shell shebang) | none | `bats tests/shell` + `pytest tests/python` |

Everything else is `NOT COVERED`, with the reason printed. Two are worth knowing:
`tests/` itself, because a test is proven by mutating the code it pins rather
than by reverting itself; and anything under `lib/`, because a superproject diff
carries only a submodule's pointer and never its content. Clear one by mutating
it by hand and naming the result in the commit body, or accept it with
`--allow-incomplete`.

### Which tests judge each file

**Each changed file runs against its own tests.** A run prints `tests per file:` first. A
file gets the filter of the first `--tests-for GLOB=FILTER` it matches, else the test files
that name its stem as a whole word (Catch2's `[#test_<file>]` tags, under `-#`; a stem more
than 12 files name counts as none), plus the cases in other files carrying a tag those
files own (two thirds of its cases, at most 3 other files), else `--tests`. A script under `scripts/` runs the
`.bats` and pytest files that name it (its file name, or a Python script's import stem):
with only one of the two, that one judges it; with neither, both whole suites do, which is
slow. A bats or pytest case red at baseline (inside the test container some fail on
the environment alone: root, no jobpool) is set aside by name, printed, and every other
case judges; a red Catch2 baseline still stops the run. Files sharing what judges
them run as one group, each group a child run with its own baseline, inside the one
`--max-minutes` budget; the worst group's exit is the run's. `--no-auto-tests` puts every file on
`--tests`, `--shell-tests` and `--python-tests`.
Generated output (`src/generated/`, `ui_xml/translations/`) is not mutated: its source is,
and the regeneration gates pin the two together.

`make mutate-diff` passes `--pool`, so a landing run shares one build and one set of worker copies across every file.

### Release runs and where it runs

**A whole-branch run is a release-class job, on an idle test host:** `--release --max-minutes
0 --pool --auto-tests-max 100 --confirm-survivors --inside 2 --first <path>`. `--pool` keeps
every hunk in one queue instead of a child run per filter. A hunk whose revert does not build
stays `uncompilable` and the run stays incomplete; `--inside N` adds up to N small mutants of
its added lines (negate an `if`, drop a call, flip an operator), each with its own verdict, and
a survivor fails the run. A Catch2 baseline red once is asked again; green the second time, the
assertions it named are printed and judge no mutant.

**`make mutate-diff` runs where workers can run** (`scripts/mutate-diff.sh`). Parallel
workers need reflink copies; a host without them (a Mac, an ext4 home) hands the run to the
test host, which mutates the PUSHED HEAD, so it refuses with uncommitted code or an
unpushed HEAD instead of judging another tree. `MUTATE_LOCAL=1` runs it here, serially. On
the test host the run first makes its checkout's venv from `requirements.txt`, since script
hunks are judged by pytest as well as bats and the image has no pytest.

---

## Related Documentation

- **[ARCHITECTURE.md](ARCHITECTURE.md):** Thread safety patterns
- **[BUILD_SYSTEM.md](BUILD_SYSTEM.md):** Build configuration
- **[HELIX_XML_FORK.md](HELIX_XML_FORK.md):** Why the XML engine is its own repo, with its own tests and CI
- **[DEVELOPMENT.md#contributing](DEVELOPMENT.md#contributing):** Code standards
