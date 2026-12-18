# Hot-code grouping for the small Linux boards

**Goal.** HelixScreen on the 110-128 MB boards (Elegoo CC1, FlashForge AD5M) settles near 10-12 MB resident instead of today's ~15.7 MB, by placing the code the running UI actually touches in one contiguous region of the binary. Nothing about behavior changes; only the order of input sections in the link does.

**Status.** Plan for review. One CC1 experiment (branch `exp/cc1-hotcode`, 49319eaf39, unpushed) proved the effect; nothing ships yet.

## What the experiment showed

The full write-up lives with the experiment; this is the part the plan rests on.

- **Why the text stays resident.** The idle loop on Home touches about 3.4 MB of code scattered across a 17.5 MB text segment. The kernel's fault-around maps the whole 64 kB window around every touched page, so about 10 MB of text stays mapped and referenced every second. Referenced executable pages are what vmscan protects longest, so on a 112 MB board they hold their place while Klipper's and Moonraker's pages get reclaimed (the 3675 / 5526 against 68 major-fault split in the comment above `-DNDEBUG` in `mk/cross.mk`).
- **The trial.** Same commit linked twice, once normally and once with the 4 KB-page trace of 180 s idle on Home placed first in `.text` and `.rodata`. Same LTO objects and the same codegen: the binaries are the same size to the byte (18,313,368 B).
- **The result, CC1, one run each, steady state after `MADV_PAGEOUT` of the text plus 120 s idle:**

| kB | Baseline | Grouped | Change |
|---|---:|---:|---:|
| Text segment RSS | 9,768 | 5,688 | **-4,080 (-42%)** |
| VmRSS | 14,684 | 10,944 | -3,740 |
| Text RSS 1 s after pageout | 8,256 | 5,412 | -2,844 |

- **Fresh RSS (the first minutes after a start) does not change**; startup and readahead have mapped nearly all of the text either way. The saving is in the state a CC1 is in after an hour or two up.
- **MemAvailable cannot show it**: it already counts clean file pages as available. The real effect is that ~4 MB of page cache stops being referenced every second, so reclaim can hand it to Klipper and Moonraker. That has not been measured yet (Phase 2).
- Today's main has grown: the ram-measured run on 3e88cf1bd1 settled at 11.3 MB of text and 15.7 MB VmRSS, against 9.8 MB of text in the experiment's baseline. If the hot set has not grown with it, main's saving is closer to 5 MB.

## 1. The ordering list: where it comes from and how it ages

### What the list holds

A checked-in text file per link target, `mk/hotcode/armv7.list`: one line per hot input section, in placement order, with the size it had when traced:

```
.text  *(.text._ZN5helix14SharedCallbackIFvvEE13invoke_inlineIPS1_EEvPv)  48
.text  *(.text._ZN17PrinterStateFoo12update.isra.*)  312
.text  *libc.a:memcpy.o(.text .text.*)  1088
.rodata  *(.rodata._ZTV19DisplayBackendFbdev)  96
```

- **Names, never addresses.** A section name survives any edit that does not rename or delete the function. Addresses change with every commit.
- **LTO clone numbers stay exact.** 7,031 of the experiment's patterns carry a clone counter (`.isra.N`, `.lto_priv.N`, `.constprop.N`, `.part.N`). Phase 1 first wildcarded them, and the link went from 13 to 27 minutes: bfd 2.36 compares every wildcard against every input section. The counters are per name and almost always 0 (22,095 of 22,107 `.isra` sections in the 12-16 map are `.isra.0`), so exact names lose little; the coverage check shows when they do.
- **Archive members by name.** libc, libstdc++, libm, libpthread, libhv and libgcc members (`*libc.a:memcpy.o(...)`) are stable as long as the toolchain image is.
- **Sizes are for the coverage check only.** The linker ignores them.

### How it is produced

The trace runs on a lab CC1 against the release-style armv7 binary of the commit being traced, its `.sym` file and a link map (`-Wl,-Map`). It takes about 15 minutes of device time:

1. `read_ahead_kb=0` on the boot device, restart HelixScreen, 3-4 minutes on Home.
2. `process_madvise(MADV_PAGEOUT)` on the r-x segment, then `posix_fadvise(DONTNEED)` on the binary, so nothing of it is in page cache.
3. 180 s idle on Home, then read `/proc/<pid>/pagemap` for the segment. With nothing cached, fault-around has no neighbors to map, so the present pages are the touched pages.
4. `read_ahead_kb` back to its old value (128).
5. On the host: map the present pages onto the link map's input sections, normalize names, and write the list.

The scripts already exist in the experiment (`hc.sh`, `pageout.py`, `pmdump.py`, `mkorder.py`) and move into `scripts/hotcode/` with the device steps behind `helix-claim take device:<name>` and a print_stats check.

**Alternatives considered:**
- **A portable trace from a desktop or emulator run.** The desktop build is x86-64, `-O2`, with SDL and the mock client, so its set of functions after inlining is different, and its fbdev/evdev and libc paths are not the device's. `qemu-arm` with an execution plugin could trace the real armv7 binary, but it needs a framebuffer, input and a Moonraker, which is a project of its own. Not for Phase 1. Revisit only if device time becomes the bottleneck.
- **GCC PGO.** Rejected in the experiment: it changes inlining and branch layout too, reaches none of the prebuilt libraries, and needs an instrumented binary running next to Klipper on a 112 MB board.
- **A refinement pass on the grouped binary.** A section is counted hot when any of its pages is present, so a cold function sharing a 4 KB page with a hot one rides along. A second trace on the grouped binary, where the hot region is dense, trims that. Expected to take the 3.3 MB hot region down a few hundred kB (see section 3).

### When names go stale

- **An unknown or renamed name matches nothing.** That section lands where the default script puts it, in `.text`, as today. The link never fails. Verified on both the armv7 (binutils 2.36.1) and MIPS (2.40) toolchains with a pattern for a symbol that does not exist.
- **A stale list costs only part of the saving.** A function that became hot after the trace sits in cold code, and its 64 kB window gets mapped. The measured cost of missing code: the 344 kB of hot text the 180 s trace missed held its own windows resident.

### Coverage check in CI

Every armv7 link that uses the list also writes a link map (it costs seconds against a 14-minute LTO link). `scripts/hotcode/coverage.py <list> <map>` reports:

- **byte coverage**: the bytes of listed sections found in the hot output section, against the bytes the list says it had. The headline number.
- **name coverage**: listed patterns that matched at least one input section.
- the 20 largest listed sections that no longer match, so a refresh can be judged at a glance.

It prints one line into the build log and a GitHub annotation. **Below 85% byte coverage it warns; it never fails a build.** The release workflow uploads the coverage line with the symbols artifact so each release records it.

### Refresh cadence

Refresh when the coverage check warns, and at each `x.y.0` release candidate regardless. A refresh is: build the candidate, trace it on the lab CC1, regenerate the list, commit it on its own (`build(hotcode): refresh armv7 list at <sha>, coverage N%`). Before setting the threshold for good, measure decay once: link the experiment's 12-16 list against main today and record its coverage and its steady text RSS.

## 2. Mechanism per toolchain

### The link change: a small `INSERT` script, not a copy of the default script

The experiment copied bfd's whole default `-static` script and edited it. That ties the build to one exact binutils version. Instead, generate a short script that augments the default one:

```ld
SECTIONS
{
  .text.helix_hot : {
    PROVIDE_HIDDEN(__helix_hot_text_start = .);
    *(.text._ZN5helix14SharedCallbackIFvvEE13invoke_inlineIPS1_EEvPv)
    *libc.a:memcpy.o(.text .text.*)
    ...
    PROVIDE_HIDDEN(__helix_hot_text_end = .);
  }
}
INSERT BEFORE .text;
SECTIONS
{
  .rodata.helix_hot : { *(.rodata._ZTV19DisplayBackendFbdev) ... }
}
INSERT BEFORE .rodata;
```

- With `INSERT`, `-T` keeps bfd's built-in default script and adds these statements to it. A section is placed by the first statement that matches it, and the inserted statements come first.
- **Proven on both toolchains today** with a three-function `-Os -flto -ffunction-sections -static -Wl,--gc-sections` program (scratch test, not committed): on armv7 (GCC 10.3, ld 2.36.1) and MIPS (GCC 13.2, ld 2.40), the listed functions moved into `.text.helix_hot` in list order between `.init` and `.text`, inside the same R E segment, an unknown pattern was ignored, and on armv7 `.ARM.exidx` had entries for the moved functions, sorted.
- The hot output section sits between `__executable_start` and `_etext`, so the crash handler's text bounds and the LVGL dispatch-callback bounds gate (`helix_get_text_bounds`) cover it unchanged.
- The two `__helix_hot_text_*` symbols cost nothing and make the region addressable from code (section 3, idea 4) and from the coverage check.

**Build wiring** (all in `mk/cross.mk`'s armv7 block plus one rule):
- `HOTCODE_LIST ?= mk/hotcode/armv7.list`. `HOTCODE=0` (or an empty `HOTCODE_LIST`) gives today's link exactly.
- `$(BUILD_DIR)/hotcode.ld` is generated from the list by `scripts/hotcode/gen_ld.py` (milliseconds, deterministic, depends only on the list), and the link depends on it.
- `TARGET_LDFLAGS += -Wl,-T,$(BUILD_DIR)/hotcode.ld -Wl,-Map,$(BUILD_DIR)/helix-screen.map`.
- `gen_ld.py` drops what the experiment learned to drop: linker-generated inputs (`*linker stubs*`, veneers), merged string sections (`.rodata.str*`, which ld merges across every input), and generic `.text` inputs from ltrans partitions.
- `ad5m-br` (the buildroot dynamic AD5M build) is not touched.

### Per-target facts (checked in the toolchain images today)

| Target | Boards | Toolchain | ld | `--section-ordering-file` | gold | Link | Plan |
|---|---|---|---|---|---|---|---|
| armv7 | CC1, AD5M (110-112 MB) | ARM GCC 10.3-2021.07 | bfd 2.36.1 | no | 1.16, has `--section-ordering-file` | `-static -flto` (serial ltrans, ~14 min) | **Phase 1.** INSERT script |
| mips | K1 family, AD5X, Creator 5 Pro | ct-ng GCC 13.2, musl | bfd 2.40 | no | none | `-static -flto=auto` | Phase 3, only if a K1 measures under pressure |
| snapmaker-u1 | U1 (aarch64) | Debian GCC 14.2 | bfd 2.44 | **yes** | none | dynamic glibc, static libstdc++ | Candidate: the U1's `apps` memcg counts our file pages. Decision 6 |
| pi / pi32 | Raspberry Pi, CB1 (1-4 GB) | Debian GCC 10.2 | bfd 2.35.2 | no | 1.16 | dynamic | No. No memory pressure |
| k2 | K2 series | Bootlin GCC 12.3, musl | bfd 2.41 | no | none | `-static -flto=auto` | No measured need |

- **Why not gold on armv7.** It has `--section-ordering-file`, but switching linkers changes far more than order (relaxation, exidx handling, `-u` and weak-symbol extraction from the static pthread archive that #2252 depends on), and gold is deprecated upstream. The INSERT script keeps the existing bfd link.
- **Why not lld.** None of the images ship it, and its LTO plugin would have to match GCC's LTO bytecode, which it cannot. Not viable with GCC LTO.
- **Why not wait for a newer binutils on armv7.** binutils 2.43+ has `--section-ordering-file` in bfd, but moving the armv7 toolchain off GCC 10.3 is a project of its own (glibc 2.33 sysroot vs the boards' 2.23/2.25). The INSERT script works on 2.36 and keeps working on a newer one.

### Risks of the mechanism

| Risk | Status |
|---|---|
| LTO renames sections | ltrans output keeps `.text.<symbol>` with `-ffunction-sections` (experiment, and today's scratch test). Clone counters stay exact; coverage shows drift |
| `-ffunction-sections` missing on some code | Every armv7 object is built with it. Libraries in the toolchain's sysroot are matched per archive member instead |
| Merged string sections | Left to the default script. They are where the next saving is (section 3) |
| ARM branch range and veneers | The binary is 18 MB, inside ARM's ±32 MB `bl` range; reordering adds no veneers. MIPS `jal` reaches 256 MB |
| `.ARM.exidx` | ld sorts it across output sections; entries for moved functions are present (scratch test). The experiment's table came out 0x30 bytes smaller from merged entries |
| Static pthread `-u` list | Untouched: the same archives, the same `-u` flags. `check_static_pthread_symbols.sh` still runs at `symbols` |
| Toolchain image upgrade | Archive member names may change; coverage drops and warns, nothing breaks |

## 3. Does anything undo it, and what else adds to it

### Readahead and fault-around on boards that are not under pressure

- **They do not undo it; they make it irrelevant.** A board with free memory never reclaims our text, so all 17.5 MB stays resident whatever the order (K1C, 214 MB, 10.4 h up: 24.5 MB binary-mapped, 137 MB available, swap untouched). Grouping only changes which pages come back after reclaim, so there is nothing to lose there and nothing to gain.
- **Under pressure they work for it.** After reclaim, a fault in the hot region maps a 64 kB window that is all hot code. Read-around on a major fault (up to `read_ahead_kb`, 128 kB) fills page cache around it, and in the hot region those neighbors are pages the loop needs next anyway. The refault test measured exactly this combined behavior.
- **Fresh starts look the same.** For the first minutes the whole text is resident from startup; grouping shows up only once reclaim has run.

### Extra ideas, ranked by expected MB against cost (not to be built in this plan)

| # | Idea | Expected (CC1 steady) | Cost | Notes |
|---:|---|---:|---|---|
| 1 | **Rodata ordering, second pass.** Order string literals by owning object, or split `.rodata.str*` with `-fno-merge-constants` on our sources only and list them; plus the hot font glyph arrays | **0.5-1.0 MB** | M | 2,032 kB of the grouped binary's 5,688 kB steady was rodata; only 947 kB of named rodata was ordered |
| 2 | **Refinement trace on the grouped binary** (section 1) | 0.2-0.5 MB | S (one more 15-min trace) | Removes cold functions that shared a page with hot ones |
| 3 | **Print-time trace, unioned with idle** | Keeps the saving during prints; no idle gain | S device time, needs a print | During a print the status panel and progress code run; without them in the list, a print brings its windows back. Pressure is highest during a print |
| 4 | **`MADV_COLD` on `[__helix_hot_text_end, _etext)` 60 s after startup settles** | 0 steady; reaches the steady state at once instead of after an hour or two | S | Cold pages go to the inactive list first, so Klipper never competes with our startup code. Only meaningful after grouping, since now the cold range is known |
| 5 | **`MADV_RANDOM` on the cold range** | 0-0.3 MB of page cache | S | Stops read-around on cold faults (a settings visit) from pulling 128 kB of cold neighbors into cache |
| 6 | **Hot/cold splitting inside functions** (error paths of hot functions) | 0.3-0.8 MB of the 3.3 MB hot region | H | Needs PGO's `-freorder-blocks-and-partition` with a profile, or `[[unlikely]]`/`__attribute__((cold))` by hand. The cost and the A/B confound that ruled PGO out still apply |
| 7 | **Shrinking cold code** (`-fno-exceptions` on our sources, `HELIX_HAS_*` gates, smaller fonts) | **Much less than before grouping**: cold code stops being resident, so its bytes cost flash and fresh-start RSS, not steady RSS | M | Re-rank cc1-memory's items 2 and 3 after Phase 2. Bytes inside the hot set still count |
| 8 | Align the hot region's end to 64 kB | ≤ 64 kB | trivial | One fault-around window at the boundary |

`-Os` on cold code is already the case on armv7 (the whole build is `-Os`). On MIPS (`-O2`, 24% larger than `-Os`), a mixed hot `-O2` / cold `-Os` build is possible but has no measured need.

## 4. Measurement

### Per-binary device procedure

The method from the ram-measured run (`ramtab/measure.sh`) and the experiment (`hc.sh`), on the lab CC1, standby, `print_stats` checked before every restart, under `device:cc1`:

1. Install the binary (mode 755: busybox `cp` onto the old file leaves 644 and init's `[ -x ]` exits silently), start through `gui-switcher restart`, confirm `/proc/<pid>/exe` md5.
2. **Fresh:** 5 min idle on Home; `/proc/<pid>/status`, `smaps_rollup`, text-segment RSS from `smaps`, `/proc/meminfo`.
3. **Steady:** `clear_refs`, `MADV_PAGEOUT` on the r-x segment, then text RSS at +1 s, +8 s, +120 s and a full snapshot at +120 s.
4. **Settled:** where a long run exists (below), the as-found numbers after hours up.
5. Two runs per binary, interleaved A, B, A, B, so drift between runs shows.

### Klipper and Moonraker major faults per hour

The test the experiment proposed and did not run. It is the one that shows the saving reaching Klipper.

- Same CC1, standby, same Klipper/Moonraker state, ustreamer running as normal. Each binary runs **2 hours idle on Home**, interleaved A, B, A, B (8 hours of device time, which can run overnight).
- Every 5 minutes, with timestamps: `majflt` (field 12 of `/proc/<pid>/stat`) for klippy, moonraker and helix-screen; helix-screen text RSS; `pgmajfault`, `pswpin` and `workingset_refault_file` from `/proc/vmstat`; MemAvailable.
- Report faults per hour from the last 90 minutes of each run (the first 30 minutes are the post-restart settle).
- A variant with a print running would be the real target, but it needs Preston's go and a cleared plate for every run. Proposed as an optional Phase 2b.

### Acceptance

On the CC1, grouped against ungrouped, same commit, two runs each:
- **Steady text RSS at least 3.5 MB lower**, and steady VmRSS at or below **12 MB** (main today: 15.7 MB).
- **Klipper + Moonraker major faults per hour no higher, target 30% lower.** If they do not move, the RSS saving is real but not what Preston needs, and the plan stops before rollout to report that.
- **No behavior change:** reaches Home, navigation answers, a symbolized crash backtrace resolves (section 5), log clean.
- **Coverage** of the shipped list at 95% or more at the commit that adds it.
- The AD5M gets the same procedure when it is back online; its numbers are recorded, not gated (it runs the same binary).

## 5. Risks

- **Crash backtraces.** Symbolization reads `nm -nC` of the binary as linked (`extract-symbols` in the `Makefile`) and the `.debug` from `objcopy --only-keep-debug`, both taken from the reordered binary itself. Order does not matter to an address-sorted map. The crash worker's `<shared library>` heuristic keys on load base and the highest symbol address, both still valid. **Check once in Phase 1:** trigger the crash handler on a grouped armv7 build (a deliberate fault from ctl in a dev build, on the CC1 or under `qemu-arm`), resolve it with `scripts/resolve-backtrace.sh --crash-file`, and confirm the frames name the right functions, including one inside the hot region. The exidx-based unwind and the stack-scan fallback both use `[__executable_start, _etext)`, which still covers the hot section.
- **Reproducible builds.** The generated script is a pure function of the checked-in list and adds no nondeterminism. The project has no bit-for-bit reproducibility today (no `SOURCE_DATE_EPOCH`, random ltrans temp names), and this does not make that worse.
- **Release build time.** No second link: the list is checked in, so the release links once, as today. The map adds seconds. The armv7 release job keeps its 14-minute serial LTO link; if that is ever a problem, `-flto=auto` on armv7 is a separate change that needs its own same-output check.
- **Debuggability of the link.** The map file is written to `build/armv7/` and not shipped. A wrong placement shows in it directly.
- **Exact revert.** Two levels:
  - one build, no code change: `make PLATFORM_TARGET=armv7 HOTCODE=0`;
  - permanently: revert the commit that adds `-Wl,-T,...` to the armv7 block. The list, the scripts and the coverage check can stay, unused, or go with it. The revert produces today's link.

## 6. Rollout

Checkpoints say what to look at and when, not how long a phase may take.

**Phase 0: decisions (this review).** Preston answers the list below.

**Phase 1: build plumbing, no device.** One worktree, MINOR-to-MAJOR sized (build files plus scripts, no `src/`).
- Move `mkorder.py` and the device scripts into `scripts/hotcode/`, split into `trace_to_list.py` (normalizes names, writes the list) and `gen_ld.py` (list to INSERT script); add `coverage.py`.
- Wire `HOTCODE_LIST` / `HOTCODE` into the armv7 block; generate the list from the experiment's 12-16 trace and map.
- Tests: `gen_ld.py` and `coverage.py` get Python tests built from real failure modes (an unknown name, a clone-counter change, a linker-stub input, a `libstdc++.a` member with `+`), each proven red by a hand break. A link test of the INSERT script on a small program in the armv7 and MIPS images.
- *Checkpoint, after the first armv7 link on zeus:* coverage of the 12-16 list against main, the link time against the last armv7 build, and the hot region's size. If coverage is under 70%, take a fresh trace before Phase 2.

**Phase 2: device acceptance on the lab CC1.** Device time scheduled through the coordinator.
- A fresh trace of main if Phase 1 asked for one (15 min), the per-binary procedure (about 1.5 hours for two A/B pairs), the crash-backtrace check, then the overnight major-fault run (8 hours).
- *Checkpoint, after the per-binary A/B pairs:* the steady text and VmRSS numbers against the acceptance line. Stop and report if the saving is under 3 MB.
- *Checkpoint, after the overnight run:* faults per hour. This is the go/no-go for shipping.

**Phase 3: ship on armv7.** Lands on the next main train with the coverage check in CI; release notes say "lower steady memory on the CC1 and AD5M". AD5M measured when it is online. `docs/devel/BUILD_SYSTEM.md` gets a "Hot-code ordering" section (how to refresh, how to turn off), `docs/devel/PERFORMANCE.md` the numbers; this plan file is deleted in that change.
- *Checkpoint, one beta later:* the coverage line from the release build, and one as-found CC1 sample after hours up.

**Phase 4: extras and other targets,** each its own small change after Phase 3: the refinement trace and rodata pass (ideas 1-2), the print-time union (3), `MADV_COLD` on the cold range (4). MIPS and the U1 only on a measurement that shows pressure.

## Decisions for Preston

1. **Mechanism: a generated `INSERT` linker script on the existing bfd link** (recommended), rather than switching armv7 to gold or upgrading its toolchain. Smallest change, proven on both static toolchains, and it outlives a binutils upgrade.
2. **Targets: armv7 (CC1 + AD5M) only, first** (recommended). MIPS (K1 family) waits for a K1 measured under pressure: the K1C measured today had 137 MB available. Pi: no.
3. **Trace source: the lab CC1, idle on Home, as the canonical list** (recommended), with an AD5M trace unioned in when it is online. No desktop or emulator trace for now.
4. **Refresh: when the coverage check warns (below 85%) and at each `x.y.0` release candidate** (recommended). The CI check warns and never fails.
5. **Device time on the lab CC1 for Phase 2:** about 2 hours of attended runs plus one 8-hour overnight major-fault run, scheduled with the coordinator (recommended: yes). Optional: the same fault test during a real print, which needs your go and a cleared plate for each run (recommended: later, in Phase 4 with the print-time trace).
6. **Snapmaker U1:** its `apps` memcg counts our file-backed pages, and its bfd 2.44 has `--section-ordering-file`. Recommended: no work until the U1 is back from maintenance and a memcg sample shows our text near the cap.
7. **Default on in release armv7 builds, with `HOTCODE=0` as the off switch** (recommended), after Phase 2 passes.
8. **Release line: main (1.2) only** (recommended). No port to `release/1.1`: a build-layout change is not a stable-line fix.
