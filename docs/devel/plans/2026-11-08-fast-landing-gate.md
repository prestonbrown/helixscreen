# A faster landing gate: what is left (#2004)

Status: #2004 is closed. These cuts and questions are open and have no issue.

Shipped: per-step rows in the gate's history, rebuild instrumentation (`app-build.why.log`),
bats starting beside the build, the app lane's steps side by side, and the bats selector on
`release/1.1` (`docs/devel/BUILD_SYSTEM.md`).

## Open cuts

| # | Cut | Risk to what the gate catches |
|---|---|---|
| 1 | Run the gate's local lanes where cores are free (zeus, or helix-dev), thelio as fallback. Needs GNU `parallel` in `helix-tsan`, headless SDL for `ui`, and `esp32` either with docker in the container or left on thelio | None: same steps, same commit |
| 2 | Name the cause of a full 1,814-unit rebuild from `app-build.why.log`. Candidate: two parses writing `.build-flags.new` at once | None |
| 6 | Skip steps a diff cannot affect (`plugin` without a plugin change). Do not path-gate `ui` or `python`, which reach most of the tree | Medium |
| 7 | Rebalance the slowest CI shards | High: CI's 8-shard layout is what `ci-shards` checks, and a use-after-free crashes only beside the neighbors CI gives it |
| 8 | Test-impact selection for the C++ shards, only as an early "first red" signal | High as a replacement for the full run (below) |
| 9 | A shared compile cache between thelio and zeus | None; small gain |

### Replaying stem selection against today's red gates

`scripts/mutate_diff.py#auto_tests_filter`, run over each red gate's changed `src/` and `include/`
files (source text at the red commit, test sources from main today), plus every changed test
file. A file whose stem names too many tests returns no filter, which here means "run all".

| Red gate | Base | Changed code files | Files with no filter | Test files the filters name | Failing file named? |
|---|---|--:|--:|--:|---|
| ea36bbac3e | 6ed5d40002 | 73 | 30 | 161 | no (`test_print_status_widget_detailed_format`) |
| e5af2c8998 | 6ed5d40002 | 112 | 39 | 199 | no (`test_persisted_setting`) |
| 45e0c6567f | v1.1.0-beta.17 | 100 | 26 | 215 | no (`test_xml_bind_compose`) |
| 2efbeed9b5 | v1.1.0-beta.17 | 127 | 28 | 275 | yes, both |
| e5d00a9b31 | v1.1.0-beta.17 | 163 | 40 | 331 | no, neither |

Every batch has 26 to 40 files whose stem reaches too many tests (`app_globals.h`,
`ams_state.h`, `moonraker_client.h`), so the safe rule, any unfiltered file runs everything,
runs the whole suite on all five and saves nothing. The narrow union of filters misses four
of five. The persisted-setting mirror is the clearest case: it reads every settings table,
and no stem rule connects it to the setting that was added. Selection is worth building only as an early "first red" signal
inside the lane, never in place of the full CI-layout run.

## Proving the gate still catches what it caught

Every change to the gate is replayed against the reds it has seen. The corpus, from the logs
above and from CI:

| SHA | Tree | Red step | What failed |
|---|---|---|---|
| ea36bbac3e | main-batch46 | ci-shards | `tests/unit/test_print_status_widget_detailed_format.cpp:198` |
| e5af2c8998 | main-batch46 | ci-shards | `tests/unit/test_persisted_setting.cpp:571` (the setting mirror, fixed in 08b7539ae1) |
| 45e0c6567f | beta18 | ci-shards | `tests/unit/test_xml_bind_compose.cpp:269` |
| 2efbeed9b5 | beta18 | ci-shards | `test_context_menu.cpp`, `test_printer_retarget.cpp:177` |
| e5d00a9b31 | beta18 | ci-shards | `test_prep_start_waiter.cpp:199`, `test_queued_job_start.cpp:516` |
| eeaa26e97e | beta17-recut | ci-shards | sweep log for it is gone; rerun to name it |
| 30381fe81f | beta18 | bats, quality | bats `not ok 575` (override_store_ assignment lint); quality: 2 `src/` files undecided for ESP32 |

CI reds after a gate had passed, which the new gate should catch and the old one did not:

| SHA | CI job | Step |
|---|---|---|
| 76b83226c5 | Build; esp32-build | Shell Tests (BATS); Size budget gate |
| 6ed5d40002, c28bd362f0 | Build | Test (Ubuntu 22.04, leg 1) |
| 571922dbb6 | Build; esp32-build | Shell Tests (BATS); Build firmware |
| c8d1c7dd62, 19f739092d | esp32-build | Build firmware |
| c12f253eab | Code Quality | Python script tests |

Procedure, run once per gate change, on zeus:

1. For each corpus SHA, a scratch worktree at that SHA with the new `scripts/land-gate.sh` and
   its helpers copied over it, and `LAND_GATE_BASE_REF` set to the base that gate used.
2. Run only the steps the change touches (`STAGES=`), so a bats change replays bats, and a
   selection change replays the step it selects for.
3. Pass: every red step is red again with the same test named. A green on a corpus SHA blocks
   the change.
4. For a selection cut, the cheap check first: run the selector over (base, SHA) and confirm
   the failing file is selected, as the replay above does. Only a selection that passes that
   goes to a real run.
5. Add each new red gate to the corpus as it happens, from the ledger's SHA and step columns
   (the history row).

The corpus reaches no CI red in the `esp32` size budget or firmware link, which the gate does
not run. Those stay out of scope here.

## Open questions

1. May the gate's local lanes move to zeus (cut 1)?
2. Should `make release-gate` force `BATS_ALL=1`, given that the nightly covers main only?
3. Is a selected C++ "first red" signal wanted at all, given the replay result?
