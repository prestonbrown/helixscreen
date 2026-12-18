# Test time and development flow

Preston, 2026-11-30: the system still lets us down on development efficiency, and test time is the
centre of it ("I have a feeling we have a lot of dumb useless tests"). This plan fixes it with
infrastructure plus rules. It is deleted in the change that finishes the last phase.

## What we measured

- The unit suite grew from 24,043 to 27,856 test cases in November (2,139 files). A full C++ sweep
  stayed at 270-320 s at best and has run 460-620 s in the last two weeks; landings got faster only
  because #2004 selects the tests a change reaches.
- Main's Build median is 48-64 min. A push to main replaces the pending Build of the commit before
  it (one pending run per concurrency group), so on a busy evening no Build finishes for hours, and
  a release needs a hand-held pause of main.
- One evening's false reds: fixed `/tmp` paths shared by parallel processes (187 of 192 runs red),
  an order-dependent environment cache, `test_land_gate_select.bats` reading the branch name, a
  layout test pinning a superseded rule, a macOS job that never got a runner. None was a product bug.

## Phase 1: measure where test time goes (audit, read-only)

One audit produces `docs/devel/plans/test-audit-2026-12.md` with data, not opinion:

1. **Time.** A full sweep with `--durations yes` on a quiet zeus, three runs, per test case. Rank by
   median time. Report the share of suite time in the top 50, 200 and 1000 cases, and every case
   over 250 ms that is not tagged `[slow]`.
2. **Weight.** Assertion counts per case (some shards run over a million assertions): every case
   with more than 1,000 assertions, which usually means an assertion inside a pixel or item loop.
3. **Value.** Candidates for deletion, each with the evidence:
   - cases that pin copy (label text, translation strings) rather than behavior;
   - cases with no assertion, or only `REQUIRE(x != nullptr)` on something just constructed;
   - near-duplicate cases (same fixture, same calls, different literal), and parameter sweeps that
     cover one branch hundreds of times;
   - cases that killed no mutant in any `mutate-diff` record under `build/mutation*` and the series
     records in commit bodies (they may still be useful; flag, do not condemn);
   - whole files whose subject was deleted or replaced.
4. **Shape.** Fixture cost: how much of the time is LVGL/XML setup per case rather than the code
   under test, and which fixtures could be shared or made lighter.

The audit ranks every finding by seconds saved and risk, and proposes batches.

## Phase 2: cut and speed up (agents, in batches, by the audit's ranking)

- Delete the useless cases the audit names; each deletion batch says what behavior each removed case
  pinned and which remaining case covers it, or that nothing should.
- Collapse loops of assertions into one assertion per region; replace sleeps with waits on the event.
- Lighten or share the heaviest fixtures.
- Target: full sweep back under 240 s on zeus with no loss of mutation kills on a fixed sample.

## Phase 3: infrastructure that keeps it fixed

1. **CI concurrency:** main's Build and esp32-build group by commit, so a push never replaces another
   commit's pending run. The macOS job moves out of the Build status (its own workflow, not in
   `latest-green-sha.sh`'s required set), so GitHub runner shortages cannot turn main red.
2. **Test time ledger:** land-gate keeps per-case durations from every sweep in
   `~/.local/state/helixscreen/test-durations.tsv`; `make test-time-report` prints the slowest cases,
   the growth since last week, and any non-`[slow]` case over budget.
3. **Flake hunt:** `make flake-hunt` runs the suite in random order across parallel processes several
   times on zeus and reports any case that fails in some runs but not others; the nightly runs it.
4. **Lints:** no fixed `/tmp` path in unit tests (in progress), and a process-global (environment,
   cache) a case sets must be restored by the case or its fixture.
5. Fix `test_land_gate_select.bats` to pin its branch, so a release gate is green.

## Rules (CLAUDE.md, tests/CLAUDE.md, helix-ops)

- **A test case has a time budget:** under 100 ms, or tagged `[slow]` with a reason. The ledger
  reports offenders weekly; a new offender is fixed or tagged in the change that added it.
- **A test earns its place:** it pins a behavior a user or caller depends on, and it went red when
  that behavior was broken. Copy, layout literals and "constructs without crashing" are not
  behavior. A test that only restates the implementation is deleted, not maintained.
- **Assertions per case:** one per region or item class, never per pixel or per element of a sweep.
- **No shared state across processes or cases:** temp files under a per-run directory, process
  globals restored. Lint-enforced.
- **A false red is a bug with an owner,** filed and fixed, never rerun and forgotten.
- **Main lands on a train:** batches every 2-3 hours (urgent fixes and release blockers excepted), one
  gate per batch, one review per batch.
- **Network-facing features get a threat check before they are built** (authentication, origin and
  rebinding, size limits, input validation, exact revert), not after review rounds.
