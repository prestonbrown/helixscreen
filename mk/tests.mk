# Copyright (c) 2025 Preston Brown <pbrown@brown-house.net>
# SPDX-License-Identifier: GPL-3.0-or-later
#
# HelixScreen UI Prototype - Test Module
# Handles all test compilation and execution targets

# Parallel Test Execution Infrastructure
# Uses Catch2 sharding (--shard-count N --shard-index M) to split tests across
# multiple processes. Each shard runs in its own process with its own LVGL
# instance, avoiding thread-safety issues entirely.
#
# Per Catch2 best practices, use more shards than cores to avoid long-tailed
# execution from uneven test distribution.

# Detect CPU count for parallel sharding (3x cores to avoid fat shards)
# Supports: Linux (nproc), macOS (sysctl), fallback to 4 cores
NPROCS := $(shell echo $$(( $$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4) * 3 )))

# Detect timeout command: GNU timeout on Linux, gtimeout (from coreutils) on macOS
TIMEOUT_CMD := $(shell command -v timeout 2>/dev/null || command -v gtimeout 2>/dev/null || echo "")

# Per-shard timeout in seconds — safety net for infinite hangs only.
# Must be generous: some shards with threading tests take 60-90s under load.
# A sweep stretches it by the load other work puts on the host when the sweep
# starts, at most to twice (scripts/shard_budget.sh): a shard a busy host
# starves is slow, not hung, and the budget is for hangs.
SHARD_TIMEOUT := 300

# Timeout for a single-process run of the binary on a tag or filter (`make t`),
# which can be a whole tag rather than one shard's slice of the suite.
TEST_TIMEOUT ?= 900
# Timeout for a single-process run of the whole suite (test-serial, test-verbose).
SUITE_TIMEOUT ?= 3600

# Runs the rest of the line under a $(1)-second timeout. SIGTERM first, so
# Catch2 can name the test that hung; SIGKILL $(TIMEOUT_KILL_AFTER)s later,
# because a binary whose heap is corrupt can deadlock in Catch2's own signal
# handler on the malloc lock and never act on SIGTERM. Exits 124 after SIGTERM,
# 137 after SIGKILL.
TIMEOUT_KILL_AFTER ?= 30
timeout_run = $(if $(TIMEOUT_CMD),$(TIMEOUT_CMD) -k $(TIMEOUT_KILL_AFTER) $(1))

# helix-tests warns at startup when the sources changed since its link
# (tests/test_helpers/stale_binary_check.h). A run make starts follows the build
# that just brought the binary up to date, so the check would only cost a git
# scan per shard; a run typed at the shell keeps it.
export HELIX_TESTS_NO_STALE_CHECK ?= 1

# Where the helix-tests stale-binary stamp and the list of files it covers live.
TEST_STAMP_DIR = $(OBJ_DIR)
TEST_STAMP_BASE = $(TEST_STAMP_DIR)/$(notdir $(TEST_BIN))

# Where per-shard logs land. Kept (not deleted) whenever a shard fails, crashes,
# or times out, so there is something to read afterwards — see diagnose_shards.
# Override to collect artifacts elsewhere, e.g. SHARD_ARTIFACT_ROOT=$(PWD)/build
# in CI so the logs are inside the workspace and get uploaded.
SHARD_ARTIFACT_ROOT ?= /tmp

# How many times diagnose_shards re-runs a suspect shard in each triage stage
# (scripts/triage_shard.sh; TRIAGE_BUDGET caps the total time).
#
# Must be >1: a single re-run cannot tell a real fault from an intermittent one
# in either direction. A ~10% crash passes one retry ~90% of the time, and one
# reproduction is a single sample. Repeating turns the verdict into an observed
# rate. Raise it when chasing something rare.
SHARD_RETRIES ?= 3

# Seconds diagnose_shards spends triaging every failed shard of one sweep
# together. A broken header fails most shards at once, and triaging each in
# turn would take an hour; past this the remaining shards are still named and
# listed, but not re-run.
TRIAGE_TOTAL_BUDGET ?= 900

# 1 fails a shard that exits on a signal after all its assertions passed (a
# crash in teardown or at exit). CI fails it, since its step checks only the
# exit status, so land-gate sets this; the dev-loop sweep warns and triages it.
SHARD_CRASH_FAILS ?= 0

# 0 skips the check that no case left an environment variable or the working
# directory changed for later cases. The isolation listener puts each one back
# and reports it; scripts/check_env_leaks.py fails the sweep on any report. A
# tree without that script, a scratch tree a tooling test runs the recipe in,
# says so and goes on: a checker that did not run has found nothing.
ENV_LEAK_GATE ?= 1

# Shard count for the [slow] tier in test-all and test-slow. Deliberately far
# below NPROCS: most [slow] cases wait on wall-clock deadlines, and a busy box
# stretches those waits into failures. The tier runs after the fast shards
# finish, so it competes only with itself. Tests that cannot tolerate even
# this share of the box carry [serial] and run alone afterwards.
SLOW_SHARDS ?= 16

# A sweep in declaration order splits its cases by measured time
# (scripts/shard_plan.py, one --input-file per shard) rather than by Catch2's
# position, which packs a run of heavy files into one shard and sets the
# sweep's wall time by it. SHARD_WEIGHTS holds the times; `make shard-weights`
# rewrites it. SHARD_PLAN=0 splits by position. CI's unit legs run the plan
# land-gate's full CI_SHARDS sweep runs, so that sweep puts the same cases in
# one process as CI; a selected sweep plans only its subset.
# Only a sweep of at most SHARD_PLAN_MAX shards (the cores this process may
# use) is planned: with more shards than cores the shards queue for the CPU,
# the slowest no longer sets the wall time, and the plan's listing (6 s at 96
# shards) is pure cost, so those split by position. CI's layout (CI_SHARDS) is
# always planned, on a host of any size, so land-gate matches CI's composition.
SHARD_PLAN ?= 1
SHARD_PLAN_MAX ?= $(shell n=$$(nproc 2>/dev/null || echo 4); echo $$(( n > $(CI_SHARDS) ? n : $(CI_SHARDS) )))
SHARD_WEIGHTS ?= tests/shard_weights.tsv

# Catch2 shards by position, so declaration order packs a file's slow cases into
# one shard. A fixed-seed shuffle spreads them and stays reproducible; a failing
# shard's diagnostics print the exact command, order flags included.
SLOW_ORDER ?= --order rand --rng-seed 1

# How many shards RUN at once; the shard count itself never changes, because a
# different count regroups the tests and surfaces cross-test contamination.
# Three per slot of `helix-claim jobs` (the jobpool's size when one is live),
# because a shard spends most of its time waiting. With a live pool the shards
# also run in batches of three, each batch holding one pool token for its whole
# life, so every sweep on the box together runs at most three shards per token
# and shares the tokens with compiles. Asked once, when a sweep starts.
SHARD_CONCURRENCY ?= $(eval SHARD_CONCURRENCY := $(shell echo $$(($(JOBS_CLAIMED) * 3))))$(SHARD_CONCURRENCY)

# Run tests in parallel using Catch2 sharding. Leaves ran_cases, the cases the
# shards' summaries report, in the recipe's shell.
# Args: $(1) = test filter (e.g., "~[.] ~[slow]"), $(2) = shard count (default NPROCS),
#       $(3) = Catch2 order flags (default: declaration order)
# Collects PIDs and waits for all, failing if any shard fails
# Each shard is wrapped in a timeout to prevent infinite hangs, stretched by
# the host's load (scripts/shard_budget.sh); the first line says both numbers
# Each shard log starts with a host/nproc/git/ts header so flakes (e.g. #1121)
# are attributable to a shard/host instead of re-litigated each run.
# Each shard also records the case it is in to <shard>.progress, which
# triage_shard.sh reads to say where a killed shard was.
# Output is prefixed with [shard N] for clarity
define run_tests_parallel
	$(call run_snapshot,$(TEST_BIN)) budget_line=$$(scripts/shard_budget.sh $(SHARD_TIMEOUT)) || budget_line="$(SHARD_TIMEOUT) 100 0 1 0"; \
	read -r budget factor budget_load budget_cores capped <<< "$$budget_line"; \
	export SHARD_BUDGET=$$budget; \
	stretch=""; \
	if [ "$$factor" -gt 100 ]; then \
		load_text=$$(awk -v l="$$budget_load" 'BEGIN { printf "%.2f", l / 100 }'); \
		stretch=": host load $$load_text on $$budget_cores cores stretches it to $${budget}s"; \
		if [ "$$capped" = 1 ]; then stretch="$$stretch, capped at twice"; fi; \
	fi; \
	echo "$(CYAN)Running $(or $(2),$(NPROCS)) test shards, at most $(SHARD_CONCURRENCY) at once (timeout=$(SHARD_TIMEOUT)s$$stretch)...$(RESET)"; \
	mkdir -p "$(SHARD_ARTIFACT_ROOT)"; \
	shard_dir=$$(mktemp -d "$(SHARD_ARTIFACT_ROOT)/helix-shards-XXXXXX"); \
	export shard_dir; \
	shard_plan=""; shard_layout=$(or $(2),$(NPROCS)); \
	if [ "$(SHARD_PLAN)" = 1 ] && [ -z "$(strip $(3))" ] && [ $(or $(2),$(NPROCS)) -le $(SHARD_PLAN_MAX) ]; then \
		if [ ! -f scripts/shard_plan.py ] || [ ! -f "$(SHARD_WEIGHTS)" ]; then \
			echo "$(YELLOW)⚠ shards split by position: scripts/shard_plan.py or $(SHARD_WEIGHTS) is not in this tree$(RESET)"; \
		else \
			python3 scripts/shard_plan.py plan --bin "$${helix_run_bin:-$(TEST_BIN)}" --weights "$(SHARD_WEIGHTS)" \
				--shards $(or $(2),$(NPROCS)) --out "$$shard_dir/plan" -- $(1) || { \
				echo "$(RED)$(BOLD)✗ the shard plan failed (SHARD_PLAN=0 splits by position)$(RESET)"; exit 1; }; \
			shard_plan="$$shard_dir/plan"; shard_layout="plan:$$shard_plan"; \
		fi; \
	fi; \
	export shard_plan; \
	run_shard() { \
		if [ -n "$$shard_plan" ]; then set -- "$$1" -# --input-file "$$shard_plan/$$1.txt"; \
		else set -- "$$1" $(1) $(3) --shard-count $(or $(2),$(NPROCS)) --shard-index "$$1"; fi; \
		(echo "=== shard $$1/$(or $(2),$(NPROCS)) host=$$(hostname) nproc=$$(nproc 2>/dev/null || echo '?') git=$$(git rev-parse --short HEAD 2>/dev/null || echo unknown) ts=$$(date -Iseconds) budget=$${SHARD_BUDGET:-$(SHARD_TIMEOUT)}s order=$(or $(3),decl seed=0) split=$${shard_plan:+measured}$${shard_plan:-position}"; HELIX_TEST_PROGRESS_FILE="$$shard_dir/$$1.progress" $(call timeout_run,$${SHARD_BUDGET:-$(SHARD_TIMEOUT)}) "$${helix_run_bin:-$(TEST_BIN)}" "$${@:2}" 2>&1; echo $$? > "$$shard_dir/$$1.exit") | \
			tee "$$shard_dir/$$1.log" | sed "s/^/[shard $$1] /"; \
	}; \
	run_batch() { for s in "$$@"; do run_shard "$$s" & done; wait; }; \
	shards=$(or $(2),$(NPROCS)); batch=1; jp=""; \
	if scripts/helix-claim pool >/dev/null; then \
		batch=3; jp=$${HELIX_JOBPOOL:-jobpool}; \
		echo "$(CYAN)jobpool live: shards run in batches of $$batch, one pool token per batch$(RESET)"; \
	fi; \
	slots=$$(( ($(SHARD_CONCURRENCY) + batch - 1) / batch )); \
	pids=""; \
	for ((i = 0; i < shards; i += batch)); do \
		while [ $$(jobs -rp | wc -l) -ge $$slots ]; do \
			wait -n 2>/dev/null || sleep 0.2; \
		done; \
		last=$$(( i + batch - 1 < shards - 1 ? i + batch - 1 : shards - 1 )); \
		if [ -n "$$jp" ]; then \
			{ "$$jp" with-token -- bash -c "$$(declare -f run_shard run_batch)"'; touch "$$shard_dir/$$1.started"; run_batch "$$@"' batch $$(seq $$i $$last) || \
				[ -e "$$shard_dir/$$i.started" ] || run_batch $$(seq $$i $$last); } & \
		else \
			run_shard $$i & \
		fi; \
		pids="$$pids $$!"; \
	done; \
	for pid in $$pids; do \
		wait $$pid 2>/dev/null || true; \
	done; \
	failed=0; \
	suspect=""; \
	for i in $$(seq 0 $$(($(or $(2),$(NPROCS))-1))); do \
		if [ ! -f "$$shard_dir/$$i.exit" ]; then \
			echo "$(RED)$(BOLD)✗ Shard $$i timed out after $${SHARD_BUDGET:-$(SHARD_TIMEOUT)}s!$(RESET)"; \
			failed=1; suspect="$$suspect $$i"; \
		else \
			ec=$$(cat "$$shard_dir/$$i.exit" 2>/dev/null | tr -d '[:space:]'); \
			if [ "$$ec" != "0" ] 2>/dev/null; then \
				if grep -q "test cases.*|.*failed" "$$shard_dir/$$i.log" 2>/dev/null; then \
					echo "$(RED)$(BOLD)✗ Shard $$i had test failures (exit $$ec)$(RESET)"; \
					failed=1; suspect="$$suspect $$i"; \
				elif [ "$$ec" -gt 128 ] 2>/dev/null && [ "$$ec" -le 192 ]; then \
					sig=$$((ec - 128)); \
					if [ "$(SHARD_CRASH_FAILS)" = 1 ]; then \
						echo "$(RED)$(BOLD)✗ Shard $$i crashed after its assertions passed (signal $$sig)$(RESET)"; \
						failed=1; \
					else \
						echo "$(YELLOW)⚠ Shard $$i crashed after its assertions passed (signal $$sig)$(RESET)"; \
					fi; \
					suspect="$$suspect $$i"; \
				else \
					echo "$(RED)$(BOLD)✗ Shard $$i failed (exit $$ec)$(RESET)"; \
					failed=1; suspect="$$suspect $$i"; \
				fi; \
			fi; \
		fi; \
	done; \
	if [ "$(ENV_LEAK_GATE)" != "0" ]; then \
		if [ -f scripts/check_env_leaks.py ]; then \
			python3 scripts/check_env_leaks.py "$$shard_dir"/*.log; gate_rc=$$?; \
			if [ "$$gate_rc" = "1" ]; then \
				echo "$(RED)$(BOLD)✗ A test case left the process changed for later cases$(RESET)"; \
				failed=1; \
			fi; \
		else \
			echo "$(YELLOW)⚠ Environment leak gate not run: scripts/check_env_leaks.py is not in this tree$(RESET)"; \
		fi; \
	fi; \
	ran_cases=$$(cat "$$shard_dir"/*.log 2>/dev/null | grep -oE "in [0-9]+ test cases?\)|test cases: +[0-9]+" | \
		grep -oE "[0-9]+" | awk '{ s += $$1 } END { print s + 0 }'); \
	if [ -n "$$shard_plan" ]; then \
		for i in $$(seq 0 $$(($(or $(2),$(NPROCS))-1))); do \
			ran=$$(grep -oE "in [0-9]+ test cases?\)|test cases: +[0-9]+" "$$shard_dir/$$i.log" 2>/dev/null | \
				grep -oE "[0-9]+" | awk '{ s += $$1 } END { print s + 0 }'); \
			planned=$$(cat "$$shard_plan/$$i.count" 2>/dev/null); \
			if [ "$$ran" != "$$planned" ]; then \
				echo "$(RED)$(BOLD)✗ Shard $$i ran $$ran of the $${planned:-?} case(s) its plan holds (plan and logs: $$shard_dir)$(RESET)"; \
				failed=1; \
				case " $$suspect " in *" $$i "*) ;; *) suspect="$$suspect $$i" ;; esac; \
			fi; \
		done; \
	fi; \
	if [ -n "$$suspect" ]; then \
		$(call diagnose_shards,$$shard_dir,$$suspect,$(1),$$shard_layout,$(3)); \
	else \
		rm -rf "$$shard_dir"; \
	fi; \
	if [ $$failed -eq 1 ]; then \
		echo "$(RED)$(BOLD)✗ One or more test shards failed!$(RESET)"; \
		exit 1; \
	fi
endef

# One process for [slow][serial] cases ($(1): the filter), bounded like a
# `make t` run by TEST_TIMEOUT, so a hang fails the tier and says so instead of
# outliving whatever runs it. Leaves the run's exit status in $$?.
define run_serial_slow
	serial_rc=0; $(call timeout_run,$(TEST_TIMEOUT)) "$${helix_run_bin:-$(TEST_BIN)}" $(1) --durations yes || serial_rc=$$?; \
	if [ $$serial_rc -eq 124 ] || [ $$serial_rc -eq 137 ]; then \
		echo "$(RED)$(BOLD)✗ the [slow][serial] run was killed after $(TEST_TIMEOUT)s: a hung test (TEST_TIMEOUT)$(RESET)"; \
	fi; \
	(exit $$serial_rc)
endef

# Test selection for a gate. TEST_SELECT_CHANGED is the change as a
# comma-separated list of paths (land-gate passes it); scripts/gate_select.py
# reads the test build's dependency files and writes the Catch2 input file of
# the cases matching $(1) that the change reaches. Sets, in the recipe's
# shell: sel_verdict (FULL, SELECT or NONE), sel_file (the input file),
# sel_count (its cases) and sel_shards (at most NPROCS, at most one shard per
# case). sel_file and sel_shards are exported: under a live jobpool each batch
# of shards runs in a fresh bash that sees nothing else. Without
# TEST_SELECT_CHANGED the verdict is FULL, the whole filter. check_selected_ran
# fails a run whose shards ran fewer cases than were selected.
# The rule and its safety valves: scripts/gate_select.py's header.
TEST_SELECT_CHANGED ?=
TEST_SELECT_DIR = $(BUILD_DIR)/test-select

# Args: $(1) = Catch2 test spec, $(2) = name of the input file under TEST_SELECT_DIR.
define select_cases
	$(call run_snapshot,$(TEST_BIN)) sel_verdict=FULL; sel_file=; sel_count=0; sel_shards=$(NPROCS); \
	if [ -n "$(TEST_SELECT_CHANGED)" ]; then \
		sel_file="$(TEST_SELECT_DIR)/$(2).txt"; \
		sel_out=$$(python3 scripts/gate_select.py cxx --changed "$(TEST_SELECT_CHANGED)" \
			--obj-dir "$(OBJ_DIR)" --bin "$${helix_run_bin:-$(TEST_BIN)}" --filter "$(1)" --out "$$sel_file") || exit 1; \
		printf '%s\n' "$$sel_out" | sed 's/^/[test-select $(2)] /'; \
		sel_verdict=$${sel_out%% *}; \
		if [ "$$sel_verdict" = SELECT ]; then \
			sel_count=$$(wc -l <"$$sel_file"); sel_shards=$$(( sel_count < $(NPROCS) ? sel_count : $(NPROCS) )); \
		fi; \
	fi; \
	export sel_file sel_shards
endef

define check_selected_ran
	if [ "$$ran_cases" != "$$sel_count" ]; then \
		echo "$(RED)$(BOLD)✗ selected $$sel_count case(s), but the shards ran $$ran_cases$(RESET)"; \
		exit 1; \
	fi; \
	echo "ran $$ran_cases of $$sel_count selected case(s)"
endef

# Post-mortem for shards that failed, crashed, or timed out.
#
# The scratch dir survives any failure, so the evidence is there to read. For
# each suspect shard scripts/triage_shard.sh names the failing case(s) and
# re-runs them alone, alone on one pinned CPU, as the same shard again, and as
# the same shard pinned, then prints one verdict: fails alone, fails only
# pinned (timing), fails only in shard composition (order dependence or leaked
# state, with the exact repro command), or did not reproduce. An idle re-run
# with free cores is the one condition a timing flake never fails under, which
# is what the pinned runs are for. Adding or removing ANY test reshuffles
# Catch2's shard composition, so the shard number moving between runs is not
# evidence either way.
#
# Args: $(1) = shard dir, $(2) = space-separated shard indices, $(3) = filter,
#       $(4) = the shard count the run used, $(5) = its Catch2 order flags
define diagnose_shards
	echo ""; \
	echo "$(CYAN)$(BOLD)── shard diagnostics ──$(RESET)"; \
	echo "$(CYAN)logs preserved: $(1)$(RESET)"; \
	triage_budget=$$(( $(TRIAGE_TOTAL_BUDGET) * $${SHARD_BUDGET:-$(SHARD_TIMEOUT)} / $(SHARD_TIMEOUT) )); \
	echo "$(CYAN)triage: up to $${SHARD_BUDGET:-$(SHARD_TIMEOUT)}s per re-run, $${triage_budget}s for every failed shard together$(RESET)"; \
	triage_deadline=$$(( $$(date +%s) + triage_budget )); \
	for s in $(2); do \
		echo ""; \
		echo "$(BOLD)shard $$s$(RESET)"; \
		TRIAGE_RETRIES=$(SHARD_RETRIES) TRIAGE_TIMEOUT=$${SHARD_BUDGET:-$(SHARD_TIMEOUT)} TRIAGE_DEADLINE=$$triage_deadline \
			scripts/triage_shard.sh "$${helix_run_bin:-$(TEST_BIN)}" "$(1)" "$$s" "$(4)" $(3) $(5); \
	done; \
	echo ""
endef

# Report the result of the immediately-preceding test command, timing it and
# FAILING the recipe if the command failed. Captures $$? as its first action, so
# it MUST directly follow the test invocation in the recipe:
#
#   @START_TIME=$$(date +%s); \
#   $(TEST_BIN) "[tag]"; \
#   $(call report_test_result,Human label)
#
# This replaces the historical `$(TEST_BIN) ... && END=...; echo passed` idiom,
# where the `&&` only guarded the END assignment: a failing test still fell
# through the `;`-separated echo and the recipe exited 0, masking the failure.
# Args: $(1) = human-readable label for the test group.
define report_test_result
	TEST_RC=$$?; \
	END_TIME=$$(date +%s); \
	DURATION=$$((END_TIME - START_TIME)); \
	if [ $$TEST_RC -ne 0 ]; then \
		echo "$(RED)$(BOLD)✗ $(1) FAILED (exit $$TEST_RC) after $${DURATION}s$(RESET)"; \
		exit $$TEST_RC; \
	fi; \
	echo "$(GREEN)$(BOLD)✓ $(1) passed in $${DURATION}s$(RESET)"
endef

# Report the Unity test-case total behind a ctest run.
#
# ctest counts EXECUTABLES, so a suite of twelve binaries reports "12 tests"
# no matter how many cases are inside them — which makes the headline number
# useless for spotting a case that stopped being registered. Unity prints its
# own "<n> Tests <n> Failures <n> Ignored" summary per binary, and ctest always
# archives full per-test output in Testing/Temporary/LastTest.log regardless of
# --output-on-failure, so the real total is recoverable without a second run.
#
# Best-effort: silent if the log is missing or has no Unity summaries (a
# non-Unity suite, or a ctest that never got that far).
# Args: $(1) = ctest build dir
define summarize_unity_cases
	_lt="$(1)/Testing/Temporary/LastTest.log"; \
	if [ -f "$$_lt" ]; then \
		awk '/^[0-9]+ Tests [0-9]+ Failures [0-9]+ Ignored/ { t += $$1; f += $$3; n += 1 } \
		     END { if (n > 0) printf "  %d Unity test case(s), %d failure(s), across %d executable(s)\n", t, f, n }' \
			"$$_lt"; \
	fi
endef

# Test Dependency System - AUTOMATIC DISCOVERY
# Instead of manually listing every .o file (error-prone, causes CI failures),
# we use automatic discovery: include ALL app objects except a small exclude list.
#
# Benefits:
# - New source files are automatically included in tests
# - No more "undefined symbol" CI failures from forgetting to add files
# - Exclude list is much smaller and easier to maintain
#
# What we keep:
# - TEST_CORE_DEPS: Test infrastructure (Catch2, test utilities)
# - TEST_LVGL_DEPS: LVGL library objects (from submodule)
# - TEST_PLATFORM_DEPS: Platform-specific (wpa_supplicant on Linux)
# - FONT_OBJS, OBJCPP_OBJS: Assets and platform code
#
# What we replace with automatic discovery:
# - All the manual TEST_*_DEPS groups → single TEST_APP_OBJS

# Core test infrastructure (always required)
TEST_CORE_DEPS := $(TEST_MAIN_OBJ) $(CATCH2_OBJ) $(UI_TEST_UTILS_OBJ) $(LVGL_TEST_FIXTURE_OBJ) $(HELIX_TEST_FIXTURE_OBJ) $(TEST_FIXTURES_OBJ) $(LVGL_UI_TEST_FIXTURE_OBJ) $(TEST_OBJS) $(TEST_APP_OBJS_EXTRA)

# LVGL + Graphics stack (required for all UI tests)
TEST_LVGL_DEPS := $(LVGL_OBJS) $(HELIX_XML_OBJS) $(THORVG_OBJS) $(SPDLOG_OBJS)

# Platform-specific dependencies (Linux wpa_supplicant, macOS frameworks via LDFLAGS)
TEST_PLATFORM_DEPS := $(WPA_DEPS)

# Tool objects needed by tests (src/tools/ is excluded from APP_OBJS)
TEST_TOOL_OBJS := $(OBJ_DIR)/tools/xml_attribute_validator.o

# libhv dns_resolv C source needed by test_dns_resolver (not in libhv.a)
DNS_RESOLV_OBJ := $(OBJ_DIR)/tests/dns_resolv.o

# lv_evdev.c compiled with the driver enabled, for the evdev read tests. The LVGL
# library itself builds it empty on desktop; only this object defines its symbols.
# Linux only: the driver needs linux/input.h.
# This object sees lv_global_t with the evdev_discovery field the rest of the
# build compiles out, so every lv_global_t field after it sits at a different
# offset here: the tests must not exercise discovery, and the driver must reach
# no lv_global_t field beyond it.
ifeq ($(UNAME_S),Linux)
TEST_EVDEV_OBJ := $(OBJ_DIR)/tests/lv_evdev_under_test.o
else
TEST_EVDEV_OBJ :=
endif

# AUTOMATIC APP OBJECT DISCOVERY
# Include ALL application objects except those that conflict with tests.
# A test double for a filtered object may be inert, or the object may be
# linked; it may not be a copy of the logic (tests/CLAUDE.md).
#
# Exclusions (add files here ONLY if they cause linker conflicts):
#
# Group 1: App entry point
# - main.o: Has main() function, tests have their own entry point
#
# Group 2: Test-specific conflicts
# - ui_switch.o: test_ui_switch.cpp includes the .cpp directly for unit testing
# - ui_button.o: test_ui_button_defer_reuse.cpp includes the .cpp directly to
#   reach anonymous-namespace internals (defer_button_contrast_update, #924)
#
# Group 3: remote_client.o — undocumented, and no conflict was found
#   `nm -g --defined-only` over remote_client.o intersected against every object
#   under $(OBJ_DIR)/tests/ yields the empty set, and nothing in the test link
#   references it, so it is inert either way. Left excluded only because nothing
#   needs it; it is NOT load-bearing. Drop it from this list the moment a test
#   wants helix::RemoteClient.
#
# Everything else is automatically included - new files just work!

TEST_APP_OBJS := $(filter-out \
    $(OBJ_DIR)/main.o \
    $(OBJ_DIR)/ui/components/ui_switch.o \
    $(OBJ_DIR)/ui/components/ui_button.o \
    $(OBJ_DIR)/remote/remote_client.o \
    ,$(APP_OBJS) $(APP_C_OBJS))

# The PWM buzzer backend is platform-gated out of APP_SRCS (only ad5m/ad5x ship
# it), but tests/unit/test_pwm_sound_backend.cpp exercises its pure helpers on
# the host. The gate decides what SHIPS, not what is testable, so add the object
# back for the test link. $(sort) keeps this idempotent on the platforms where
# APP_OBJS already contains it.
TEST_APP_OBJS := $(sort $(TEST_APP_OBJS) $(OBJ_DIR)/sound/pwm_sound_backend.o)
# The jz_pwm backend is platform-gated out of APP_SRCS (ad5x ships it), but
# tests/unit/test_jz_pwm_sound_backend.cpp exercises its pure renderer on
# the host. The gate decides what SHIPS, not what is testable - same
# treatment as the sysfs PWM backend above.
TEST_APP_OBJS := $(sort $(TEST_APP_OBJS) $(OBJ_DIR)/sound/jz_pwm_sound_backend.o)
# The PCM pipe backend ships on MIPS only, but its unit test drives it on the
# host against a fake player: the platform gate decides what ships, not what is testable.
TEST_APP_OBJS := $(sort $(TEST_APP_OBJS) $(OBJ_DIR)/sound/pcm_pipe_sound_backend.o)
# The timelapse player's YUV converter ships in the Android app only (it needs
# libyuv); tests/unit/test_timelapse_yuv.cpp converts real images with it.
TEST_APP_OBJS := $(sort $(TEST_APP_OBJS) $(OBJ_DIR)/print/timelapse_yuv.o)

# Test Targets

# Clean test artifacts (test objects, all test binary variants).
#
# Wipes $(OBJ_DIR)/tests/ recursively so stale .o/.ccj/.d files from
# prior sanitizer runs, reordered test sources, or removed test files
# don't linger and pollute the link.
#
# test-asan and test-tsan build into $(ASAN_OBJ_DIR)/$(TSAN_OBJ_DIR), so they
# cannot leave instrumented objects in this build's paths (a plain `make test`
# would fail to link with "undefined reference to __asan_init"). Use
# `make clean-sanitizers` to drop those trees.
#
# It runs under the object directory's build lock (mk/build-lock.mk), so it
# waits for a build there and a build waits for it, and it keeps the binary
# snapshots of runs still going (scripts/bin-snapshot.sh).
ifndef _OBJ_LOCKED
clean-tests:
	@$(call build_lock_exec,$(OBJ_DIR),make clean-tests) $(MAKE) --no-print-directory _OBJ_LOCKED=1 $@
else
clean-tests:
	$(ECHO) "$(YELLOW)Cleaning test artifacts...$(RESET)"
	$(Q)rm -rf $(OBJ_DIR)/tests
	$(Q)rm -f $(TEST_BIN) $(TEST_ASAN_BIN) $(TEST_TSAN_BIN) $(BIN_DIR)/.helix-tests*.link.* $(BIN_DIR)/.helix-screen.link.*
	$(Q)scripts/bin-snapshot.sh sweep $(BIN_DIR)
	$(ECHO) "$(GREEN)✓ Test artifacts cleaned$(RESET)"
endif

# Build tests — delegates to $(TEST_BIN) which handles -j detection via Phase 1
test-build: $(TEST_BIN)
ifndef SKIP_COMPILE_COMMANDS
	@$(MERGE_COMPILE_COMMANDS)
endif

# Delete object files whose test source no longer exists, and drop the binary so
# it relinks without them. The binary goes, rather than being dated back, so a
# link that then fails leaves nothing that still runs the deleted tests. It is
# an order-only prerequisite of the link (Phase 1 below), so it runs before make
# decides whether to relink and never deletes a binary this make just linked.
#
# Deleting a test .cpp does NOT make $(TEST_BIN) out of date — the removed file
# is simply absent from the prerequisite list, nothing the binary depends on got
# newer, so make skips the link and the stale .o keeps its tests in the binary.
# The deleted tests then keep running (and can keep failing) with no source to
# read, which is deeply confusing. Cheap to check, so do it every build.
.PHONY: prune-orphan-test-objs
prune-orphan-test-objs:
	@orphans=""; \
	for obj in $(OBJ_DIR)/tests/test_*.o $(OBJ_DIR)/tests/application/test_*.o; do \
		[ -f "$$obj" ] || continue; \
		base=$$(basename "$$obj"); \
		case "$$base" in \
			test_main.o|test_fixtures.o) continue;; \
		esac; \
		src=$$(echo "$$obj" | sed 's|$(OBJ_DIR)/tests/|$(TEST_UNIT_DIR)/|; s|\.o$$|.cpp|'); \
		[ -f "$$src" ] || orphans="$$orphans $$obj"; \
	done; \
	if [ -n "$$orphans" ]; then \
		echo "$(YELLOW)Pruning orphaned test objects (source deleted):$(RESET)"; \
		for o in $$orphans; do echo "  $$(basename $$o)"; rm -f "$$o"; done; \
		rm -f $(TEST_BIN); \
	fi

# Main Test Targets
# IMPORTANT: The ~[.] filter excludes tests with tags starting with '.'
# including: [.ui_integration], [.disabled], [.benchmark], [.slow], etc.
# This is Catch2's hidden test convention.

# Build tests only (does not run)
# Delegates to test-build for parallel compilation, then shows usage hint
test: test-build
	$(ECHO) "$(CYAN)Run one filter with: make t F='[tag]'$(RESET)"

# t: the inner loop
# Build, then run exactly one Catch2 filter. F takes a tag, an exact case name,
# or any Catch2 expression, so one variable covers every way of naming a case:
#
#   make t F='[ams]'
#   make t F='AMS lane rebinds on eject'
#   make t F='[ams] ~[slow]'
#
# Quiet on purpose: no banner, no timing line. This is typed dozens of times an
# hour, and Catch2's own output is the answer.
#
# What this costs is make's dependency scan over the tree, 5 to 18s depending on
# load, against a test run of 0.05 to 0.6s. What it buys is the guarantee that
# the binary matches your source, which after an edit is not optional: `make -j`
# builds only the app, so the bare binary would report the previous build's
# numbers. When nothing has changed, run $(TEST_BIN) directly and skip the scan.
#
# An empty F is an error, never a whole-suite run. Falling back to everything is
# the reflex this target exists to replace, so a typo must not reach it. The
# guard is a parse-time conditional so a bare `make t` fails without first
# building a binary it has no filter to run.
.PHONY: t unit-sweep full-test-run land-gate test-run
ifeq ($(strip $(F)),)
t:
	@echo "$(YELLOW)make t needs a filter.$(RESET)"; \
	echo "  make t F='[tag]'             one tag"; \
	echo "  make t F='exact case name'   one case"; \
	echo "  make test-list-tags          what tags exist"; \
	exit 2
else
t: test-build
	$(Q)$(call run_snapshot,$(TEST_BIN)) rc=0; $(call timeout_run,$(TEST_TIMEOUT)) "$${helix_run_bin:-$(TEST_BIN)}" "$(F)" || rc=$$?; \
	if [ $$rc -eq 124 ] || [ $$rc -eq 137 ]; then \
		echo "$(RED)$(BOLD)✗ $(TEST_BIN) '$(F)' was killed after $(TEST_TIMEOUT)s: a hung test, or a deadlocked crash handler. TEST_TIMEOUT=<seconds> changes the limit.$(RESET)"; \
	fi; \
	exit $$rc
endif

# unit-sweep: every fast unit test, sharded across cores. Answers "did I break
# something I was not touching" for the C++ suite alone.
# Uses Catch2 sharding across multiple processes for ~4-8x speedup
# Use 'make test-serial' for sequential execution (debugging, clean output)
# Use 'make test-all' to run everything including slow tests
unit-sweep: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running unit tests in parallel (excluding slow)...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	$(call select_cases,~[.] ~[slow],fast); \
	case $$sel_verdict in \
		NONE) exit 0 ;; \
		SELECT) $(call run_tests_parallel,-f $$sel_file,$$sel_shards); $(call check_selected_ran) ;; \
		*) $(call run_tests_parallel,"~[.] ~[slow]") ;; \
	esac; \
	END_TIME=$$(date +%s); \
	DURATION=$$((END_TIME - START_TIME)); \
	echo "$(GREEN)$(BOLD)✓ Unit tests passed in $${DURATION}s$(RESET)"

# gate-unit: land-gate's C++ lane on the test host, as one job. It builds the
# test binary once, then runs the CI-layout sweep (unit-sweep, GATE_CI_NPROCS
# shards) and the [slow] tier (test-slow) side by side, each a make of its own
# over that binary. -o keeps either one from relinking or pruning it under the
# other, and SKIP_COMPILE_COMMANDS keeps them from merging compile_commands.json
# at once. Each gets the selection land-gate planned for it (GATE_CI_SELECT,
# GATE_SLOW_SELECT: TEST_SELECT_CHANGED's comma list, empty for every case).
#
# The slow tier runs under GATE_SLOW_TIMEOUT, so a hang there ends as a slow
# row of its own. The sweep's output is this target's own and its exit status
# is the target's.
# The slow tier's output follows it, after a line holding GATE_UNIT_SLOW_MARK,
# and its last line is "<mark> exit <status> in <seconds>s", from which
# land-gate writes the slow row.
GATE_UNIT_DIR = $(BUILD_DIR)/gate-unit
GATE_UNIT_SLOW_MARK := === land-gate slow tier ===
GATE_CI_NPROCS ?= $(CI_SHARDS)
GATE_CI_SHARD_TIMEOUT ?= 600
GATE_CI_SELECT ?=
GATE_SLOW_SELECT ?=
# The slow tier's bound inside the job, under land-gate's step timeout (3600 s)
# so a hang ends as a slow row of its own, never as a ci-shards TIMEOUT.
GATE_SLOW_TIMEOUT ?= 2400
.PHONY: gate-unit
gate-unit: test-build
	@mkdir -p "$(GATE_UNIT_DIR)"; \
	rm -f "$(GATE_UNIT_DIR)/slow.log" "$(GATE_UNIT_DIR)/slow.status"; \
	sub="$(MAKE) --no-print-directory -o $(TEST_BIN) SKIP_COMPILE_COMMANDS=1 SHARD_CRASH_FAILS=1"; \
	( t0=$$(date +%s); rc=0; \
	  $(call timeout_run,$(GATE_SLOW_TIMEOUT)) $$sub test-slow TEST_SELECT_CHANGED="$(GATE_SLOW_SELECT)" \
		>"$(GATE_UNIT_DIR)/slow.log" 2>&1 || rc=$$?; \
	  case $$rc in 124 | 137) echo "killed after $(GATE_SLOW_TIMEOUT)s (GATE_SLOW_TIMEOUT)" >>"$(GATE_UNIT_DIR)/slow.log" ;; esac; \
	  echo "$$rc $$(( $$(date +%s) - t0 ))" >"$(GATE_UNIT_DIR)/slow.status" ) & \
	slow_pid=$$!; \
	rc=0; \
	$$sub unit-sweep NPROCS=$(GATE_CI_NPROCS) SHARD_TIMEOUT=$(GATE_CI_SHARD_TIMEOUT) \
		TEST_SELECT_CHANGED="$(GATE_CI_SELECT)" || rc=$$?; \
	wait $$slow_pid; \
	echo "$(GATE_UNIT_SLOW_MARK)"; \
	cat "$(GATE_UNIT_DIR)/slow.log"; \
	read -r slow_rc slow_secs <"$(GATE_UNIT_DIR)/slow.status" || { slow_rc=1; slow_secs=0; }; \
	echo "$(GATE_UNIT_SLOW_MARK) exit $$slow_rc in $${slow_secs}s"; \
	exit $$rc

# full-test-run: the completion gate - the C++ unit sweep and the bats shell
# suite. TEST_HOST=1 sends the sweep to the configured test host while bats
# runs here, TEST_HOST=0 keeps both local; scripts/full-test-run.sh says what
# each setting does and holds the automatic default's switch.
#
# Ask it once, when a feature is finished. Mid-feature the question is
# `make t F='[tag]'`, and a full run cannot answer it anyway.
full-test-run:
	$(Q)TEST_HOST="$(TEST_HOST)" MAKE="$(MAKE)" scripts/full-test-run.sh

# land-gate: the pre-landing gate - what CI will judge the branch on, run before
# it reaches main. The C++ suite once, in CI's shard layout only (CI_SHARDS,
# build.yml's 8 shards across its two test legs: which tests share a process
# decides what a use-after-free corrupts), bats, CI's tests/ui slice
# and the moonraker plugin tests, and the generated-artefact freshness checks.
# The C++ lane goes to the test host as full-test-run's does (TEST_HOST); the
# rest run here in parallel. Prints a PASS/FAIL table; scripts/land-gate.sh.
# STAGES=ui,bats reruns only those steps on the commit the last run judged and
# merges their verdicts into its table.
CI_SHARDS ?= 8

land-gate:
	$(Q)TEST_HOST="$(TEST_HOST)" CI_SHARDS="$(CI_SHARDS)" MAKE="$(MAKE)" scripts/land-gate.sh $(if $(STAGES),--rerun "$(STAGES)")

# test-run: a signpost that refuses
# The shortest name that runs anything becomes the reflex, and a 96-shard run is
# the wrong answer to almost every question that prompts it. So this one refuses
# and routes the question to the target that fits it.
#
# It MUST exit non-zero and run nothing. Advice printed above a suite that then
# proceeds scrolls past while the run works, so it changes no behaviour at all.
test-run:
	@echo "$(YELLOW)$(BOLD)make test-run runs nothing. Pick the question you actually have:$(RESET)"; \
	echo ""; \
	echo "  $(CYAN)Does the thing I just wrote work?$(RESET)"; \
	echo "      make t F='exact case name'"; \
	echo ""; \
	echo "  $(CYAN)Did I break this area?$(RESET)"; \
	echo "      make t F='[tag]'"; \
	echo ""; \
	echo "  $(CYAN)Nothing has changed since the last build?$(RESET)"; \
	echo "      $(TEST_BIN) '[tag]'"; \
	echo "         Skips make's dependency scan (5 to 18s) for a 0.05 to 0.6s run."; \
	echo "         Correct ONLY when you have not edited code since that build."; \
	echo ""; \
	echo "  $(CYAN)Did I break something I was not touching?$(RESET)"; \
	echo "      make unit-sweep        C++ unit tests only, ~50s"; \
	echo "      make full-test-run     unit sweep + bats shell suite, ~2m"; \
	echo "         25s idle, minutes on a loaded box, and only worth asking once"; \
	echo "         the feature is finished."; \
	echo ""; \
	echo "  $(CYAN)May this land on main - will CI go green?$(RESET)"; \
	echo "      make land-gate         C++ in CI's shard layout + bats + tests/ui + freshness, ~10m"; \
	echo ""; \
	echo "A full run cannot tell you your feature works, only that something else broke."; \
	echo "Cadence table: tests/CLAUDE.md, 'What to run when'."; \
	exit 2

# dev-timing: what the dev loop actually costs
# Rebuilds a wall-clock ledger of every build, suite and test run from session
# transcripts, so "is this worth running" is answered from measured medians
# rather than from a guess. Output is derived and gitignored; regenerating is
# a few seconds and safe at any time.
.PHONY: dev-timing
dev-timing:
	$(Q)python3 scripts/helix-dev-timing.py

# shard-weights: rewrite SHARD_WEIGHTS, the measured case times the sweep's
# shard plan balances by. Runs the fast tier SHARD_WEIGHT_RUNS times, split by
# position into SHARD_WEIGHT_SHARDS processes, and keeps each case's median.
# Measure on a quiet zeus: scripts/test-host-run.sh exec --build -- make shard-weights,
# then copy the file back from the tree's mirror. Each process holds a jobpool
# token when a pool is live, and a run with a failing shard writes nothing: a
# case that failed early is timed short.
SHARD_WEIGHT_RUNS ?= 3
SHARD_WEIGHT_SHARDS ?= 8
.PHONY: shard-weights
shard-weights: test-build
	@$(call run_snapshot,$(TEST_BIN)) mkdir -p "$(BUILD_DIR)"; out=$$(mktemp -d "$(BUILD_DIR)/shard-weights-XXXXXX"); files=""; \
	jp=""; if scripts/helix-claim pool >/dev/null; then jp="$${HELIX_JOBPOOL:-jobpool} with-token --"; fi; \
	for r in $$(seq 1 $(SHARD_WEIGHT_RUNS)); do \
		echo "$(CYAN)shard-weights: run $$r of $(SHARD_WEIGHT_RUNS), $(SHARD_WEIGHT_SHARDS) shards, load $$(cut -d' ' -f1 /proc/loadavg 2>/dev/null)$(RESET)"; \
		pids=""; \
		for i in $$(seq 0 $$(($(SHARD_WEIGHT_SHARDS) - 1))); do \
			files="$$files $$out/$$r-$$i.xml"; \
			$$jp "$${helix_run_bin:-$(TEST_BIN)}" "~[.] ~[slow]" --durations yes -r xml::out="$$out/$$r-$$i.xml" -r compact::out=/dev/null \
				--shard-count $(SHARD_WEIGHT_SHARDS) --shard-index $$i & \
			pids="$$pids $$!"; \
		done; \
		bad=""; for p in $$pids; do wait $$p || bad=1; done; \
		if [ -n "$$bad" ]; then \
			echo "$(RED)$(BOLD)✗ shard-weights: a shard of run $$r failed; $(SHARD_WEIGHTS) is unchanged (results: $$out)$(RESET)"; \
			exit 1; \
		fi; \
	done; \
	python3 scripts/shard_plan.py weights --out "$(SHARD_WEIGHTS)" $$files && find "$$out" -name '*.xml' -delete && rmdir "$$out"

# Run unit tests SEQUENTIALLY (for debugging or clean output)
# Slower but useful when you need to see exact test ordering or debug failures
test-serial: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running unit tests sequentially (excluding slow)...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	$(call timeout_run,$(SUITE_TIMEOUT)) "$${helix_run_bin:-$(TEST_BIN)}" "~[.] ~[slow]"; \
	$(call report_test_result,Unit tests)

# Run ALL tests including slow ones (for thorough validation)
# Three tiers, in order: fast tests across NPROCS shards, [slow] across
# SLOW_SHARDS, then [serial] alone in one process.
test-all: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running fast tests in parallel...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	$(call run_tests_parallel,"~[.] ~[slow]"); \
	$(call run_slow_tiers); \
	$(call report_test_result,All tests)

# Run the HIDDEN test set — every test whose first tag character is '.'.
#
# FILTER: "[.]" selects ALL of them, not just the ones literally tagged [.].
# Catch2 appends a bare "." tag to every hidden test when it registers it
# (TestCaseInfo ctor, tests/catch_amalgamated.cpp: `if (isHidden())
# internalAppendTag("."_sr)`), and the spec parser splits a `[.foo]` pattern
# into a required "." plus a required "foo". So one `[.]` covers
# [.ui_integration], [.xml_required], [.disabled], [.skip], [.slow],
# [.benchmark], [.memprobe] and [.integration] alike. Enumerating the sub-tags
# would only rot the moment someone invents a new one.
#
# `cd $(CURDIR)` is load-bearing, not decoration. The [.ui_integration] and
# [.xml_required] tests read ui_xml/ on a RELATIVE path; from any other working
# directory they fail by the hundred and it reads as a regression. That cwd
# coupling is the main reason this set was hidden in the first place. $(CURDIR)
# is the directory make was started in, which for this tree is the repo root
# (and stays correct under `make -C`).
#
# SEQUENTIAL on purpose. Several of these own destructive global state
# (StaticSubjectRegistry deinit/re-init cycles in test_config.cpp) and several
# are timing-sensitive stress harnesses; sharding buys little here and muddies
# attribution when something goes red.
#
# Still NOT part of full-test-run — these cannot share that run's sharded, parallel,
# arbitrary-cwd execution. nightly.yml's test-all job runs the set serially from
# the checkout root; docs/devel/HIDDEN_TESTS_TRACKER.md has the inventory.
#
# Override the filter to run one slice: make test-hidden HIDDEN_FILTER='[.ui_integration]'
HIDDEN_FILTER ?= [.]

test-hidden: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running HIDDEN tests ($(HIDDEN_FILTER)) sequentially from $(CURDIR)...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	cd $(CURDIR) && $(call timeout_run,$(TEST_TIMEOUT)) "$${helix_run_bin:-$(TEST_BIN)}" "$(HIDDEN_FILTER)"; \
	$(call report_test_result,Hidden tests)

# List the hidden set without running it — the inventory behind the tracker doc.
test-hidden-list: test-build
	$(ECHO) "$(CYAN)$(BOLD)Hidden test cases ($(HIDDEN_FILTER)):$(RESET)"
	$(Q)$(call run_snapshot,$(TEST_BIN)) cd $(CURDIR) && "$${helix_run_bin:-$(TEST_BIN)}" "$(HIDDEN_FILTER)" --list-tests

# `tests` is the same vague ask as `test-run` and earns the same answer: the
# signpost, which names the target that fits the question.
tests: test-run

# KIAUH Extension Tests
# Tests that our KIAUH extension is discoverable by KIAUH's discover_extensions().
# Catches the class of bug where KIAUH crashes with IndexError because extension
# code doesn't match KIAUH's discovery conventions.

test-kiauh:
	$(ECHO) "$(CYAN)$(BOLD)Running KIAUH extension tests...$(RESET)"
	@START_TIME=$$(date +%s); \
	python3 -m unittest scripts.kiauh.tests.test_kiauh_extension -v; \
	$(call report_test_result,KIAUH extension tests)

# Shell/Bats Tests

# Run shell/bats tests for platform hooks and installer scripts. The parallel
# run holds its -j as jobpool tokens (`helix-claim hold`), so it shares the
# machine budget with compiles; without jobpool the -j is the cores. The hold
# waits briefly for a third of the pool (helix-claim hold's default floor), so
# a saturated pool delays the suite instead of running it serially.
# A jobpool with `hold --grow` also keeps the live slot count in a file that
# grows and shrinks with the pool. bats checks --jobs as a number, so it gets
# one (2: it refuses --no-parallelize-within-files below that) and
# scripts/parallel-jobs-file.sh as its parallel, which hands GNU parallel the
# file instead; parallel re-reads it as the suite runs. With no file, one
# slot runs serially and more run at the fixed count.
# Without GNU parallel bats can only run the files one after another, which
# takes the better part of an hour, so a missing parallel is an error naming
# the install. BATS_ALLOW_SERIAL=1 runs the serial suite anyway, except under
# BATS_REQUIRED=1.
# BATS_REQUIRED=1 turns a missing bats into a failure instead of a skip, for a
# gate that must not report a suite it never ran; BATS_BIN names the bats to run.
# Which files run is scripts/bats_select.py's answer: every product file, and
# each build-tooling file (tests/shell/tooling-triggers.tsv) whose paths differ
# from BATS_BASE, by default the fork point. BATS_ALL=1 runs every file.
# BATS_APP=needs or BATS_APP=without keeps only the selected files that drive
# the built app, or only the rest (bats_select.py --app), so a gate can start the
# second half before its app build ends. A half with no file in it passes.
BATS_BIN ?= bats
BATS_REQUIRED ?=
BATS_ALLOW_SERIAL ?=
BATS_BASE ?=
BATS_ALL ?=
BATS_APP ?=
BATS_GATE ?=

test-shell:
	$(ECHO) "$(CYAN)$(BOLD)Running shell tests (bats)...$(RESET)"
	@if command -v "$(BATS_BIN)" >/dev/null 2>&1; then \
		START_TIME=$$(date +%s); \
		BATS_FILES=$$(python3 scripts/bats_select.py $(if $(BATS_APP),--app "$(BATS_APP)") $(if $(filter 1,$(BATS_ALL)),--all) $(if $(filter 1,$(BATS_GATE)),--gate) $(if $(BATS_BASE),--base "$(BATS_BASE)")) || exit 1; \
		if [ -z "$$BATS_FILES" ]; then echo "✓ no shell test file selected$(if $(BATS_APP), (BATS_APP=$(BATS_APP)))"; exit 0; fi; \
		if command -v parallel >/dev/null 2>&1; then \
			jobs_dir=$$(mktemp -d); \
			BATS_BIN="$(BATS_BIN)" HELIX_JOBS_FILE=$$jobs_dir/slots scripts/helix-claim hold --grow "$$jobs_dir/slots" -- \
				sh -c 'if [ -f "$$HELIX_JOBS_FILE" ]; then \
					exec "$$BATS_BIN" --jobs 2 --parallel-binary-name "$$PWD/scripts/parallel-jobs-file.sh" \
						--no-parallelize-within-files "$$@"; fi; \
				[ "$$JOBPOOL_SLOTS" -gt 1 ] || exec "$$BATS_BIN" "$$@"; \
				exec "$$BATS_BIN" --jobs "$$JOBPOOL_SLOTS" --no-parallelize-within-files "$$@"' bats $$BATS_FILES; \
			STATUS=$$?; \
			rm -f "$$jobs_dir"/*; rmdir "$$jobs_dir"; \
		elif [ "$(BATS_ALLOW_SERIAL)" = 1 ] && [ "$(BATS_REQUIRED)" != 1 ]; then \
			"$(BATS_BIN)" $$BATS_FILES; \
			STATUS=$$?; \
		else \
			echo "$(RED)$(BOLD)✗ GNU parallel not found: bats would run the shell suite serially, for most of an hour$(RESET)"; \
			echo "  Install with: brew install parallel (macOS) or apt install parallel (Linux)"; \
			[ "$(BATS_REQUIRED)" = 1 ] || echo "  BATS_ALLOW_SERIAL=1 runs it serially anyway"; \
			exit 1; \
		fi; \
		END_TIME=$$(date +%s); \
		DURATION=$$((END_TIME - START_TIME)); \
		if [ $$STATUS -ne 0 ]; then \
			echo "$(RED)$(BOLD)✗ Shell tests FAILED in $${DURATION}s$(RESET)"; \
			exit $$STATUS; \
		fi; \
		echo "$(GREEN)$(BOLD)✓ Shell tests passed in $${DURATION}s$(RESET)"; \
	elif [ "$(BATS_REQUIRED)" = 1 ]; then \
		echo "$(RED)$(BOLD)✗ $(BATS_BIN) not found, and BATS_REQUIRED=1: a gate cannot pass a suite it never ran$(RESET)"; \
		echo "  Install with: brew install bats-core (macOS) or apt install bats (Linux)"; \
		exit 1; \
	else \
		echo "$(YELLOW)⚠ bats not found - skipping shell tests$(RESET)"; \
		echo "  Install with: brew install bats-core (macOS) or apt install bats (Linux)"; \
	fi

# helix-xml Submodule Test Suite (standalone CMake + Unity + ctest)
# lib/helix-xml is our own submodule (github.com/prestonbrown/helix-xml) and
# carries its own test suite, which the HelixScreen test binary does NOT run:
# helix-tests exercises the engine only through the app. These tests cover the
# parser, registries, expressions and malformed-input handling directly.
#
# The suite is standalone by design — it builds against a PINNED UPSTREAM LVGL
# pulled by FetchContent, never against our lib/lvgl. Ours has patches/*.patch
# applied, which inject calls to app-side symbols (helix_crash_note_*) that a
# standalone link cannot resolve; tests/CMakeLists.txt probes for that marker
# and rejects -DLVGL_DIR pointing at it. So do NOT try to save the fetch by
# pointing this at lib/lvgl.
#
# Build tree lives under $(BUILD_DIR), NOT inside the submodule. Two reasons:
# the submodule is edited in place (it is ours), so keeping generated artifacts
# out of it keeps `git status` there readable; and `make clean` semantics stay
# with the rest of the build. A developer following the submodule's own README
# may separately have lib/helix-xml/build — that one is theirs, untouched here.
#
# First configure clones LVGL and is slow + needs network. Every run after that
# is a no-op configure and ~2s of ctest.
HELIX_XML_TEST_SRC_DIR := $(HELIX_XML_DIR)/tests
HELIX_XML_TEST_BUILD_DIR ?= $(BUILD_DIR)/helix-xml-tests

# Extra args forwarded to ctest, e.g. HELIX_XML_CTEST_ARGS='-R test_expr'
HELIX_XML_CTEST_ARGS ?=

test-xml:
	$(ECHO) "$(CYAN)$(BOLD)Running helix-xml submodule tests (CMake + Unity)...$(RESET)"
	@if [ ! -f "$(HELIX_XML_TEST_SRC_DIR)/CMakeLists.txt" ]; then \
		echo "$(RED)$(BOLD)✗ $(HELIX_XML_TEST_SRC_DIR)/ not found — submodule not initialised$(RESET)"; \
		echo "  Run: git submodule update --init --recursive"; \
		exit 1; \
	fi
	@if ! command -v cmake >/dev/null 2>&1; then \
		echo "$(RED)$(BOLD)✗ cmake not found — required to build the helix-xml test suite$(RESET)"; \
		echo "  Install with: brew install cmake (macOS) or apt install cmake (Linux)"; \
		exit 1; \
	fi
	@if [ ! -f "$(HELIX_XML_TEST_BUILD_DIR)/CMakeCache.txt" ]; then \
		echo "$(YELLOW)First configure: FetchContent will clone LVGL (needs network, minutes)...$(RESET)"; \
	fi
	@START_TIME=$$(date +%s); \
	cmake -S $(HELIX_XML_TEST_SRC_DIR) -B $(HELIX_XML_TEST_BUILD_DIR) > /tmp/helix_xml_cmake.log 2>&1 || { \
		cat /tmp/helix_xml_cmake.log; \
		echo "$(RED)$(BOLD)✗ helix-xml test configure failed$(RESET)"; \
		echo "  Log: /tmp/helix_xml_cmake.log"; \
		exit 1; \
	}; \
	scripts/helix-claim hold -n $(NPROC) -- sh -c 'exec cmake --build "$$0" -j "$$JOBPOOL_SLOTS"' $(HELIX_XML_TEST_BUILD_DIR) > /tmp/helix_xml_build.log 2>&1 || { \
		cat /tmp/helix_xml_build.log; \
		echo "$(RED)$(BOLD)✗ helix-xml test build failed$(RESET)"; \
		echo "  Log: /tmp/helix_xml_build.log"; \
		exit 1; \
	}; \
	ctest --test-dir $(HELIX_XML_TEST_BUILD_DIR) --output-on-failure --no-tests=error $(HELIX_XML_CTEST_ARGS); \
	$(call report_test_result,helix-xml submodule tests); \
	$(call summarize_unity_cases,$(HELIX_XML_TEST_BUILD_DIR))

# Out-of-Process UI Tests (pytest, tests/ui/)
# Named test-ui-pytest, not test-ui: that name is already taken by the
# in-process Catch2 convenience target above ([navigation],[theme],[wizard]).
# Renaming the existing one to make room was out of scope for wiring this
# suite in -- see docs/devel/UI_TESTING.md for what each covers.

# Run the out-of-process pytest suite (tests/ui/) against the real binary via
# `helix-screen ctl`. This is the FULL suite including the 8 golden-image
# tests -- locally, that's the point; CI runs a narrower slice (see
# .github/workflows/build.yml) because goldens are sensitive to renderer/font
# rasterization across machines.
test-ui-pytest:
	$(ECHO) "$(CYAN)$(BOLD)Running out-of-process UI tests (pytest, tests/ui/)...$(RESET)"
	@if [ ! -x "$(VENV_PYTHON)" ]; then \
		echo "$(RED)$(BOLD)✗ Python venv not found — run 'make venv-setup' first$(RESET)"; \
		exit 1; \
	fi
	@if [ ! -x "$(BIN_DIR)/helix-screen" ]; then \
		echo "$(RED)$(BOLD)✗ $(BIN_DIR)/helix-screen not built — run 'make -j' first$(RESET)"; \
		exit 1; \
	fi
	@START_TIME=$$(date +%s); \
	$(VENV_PYTHON) -m pytest tests/ui/ -v; \
	$(call report_test_result,Out-of-process UI tests)

# CI's slice of the same suite, exactly as .github/workflows/build.yml's
# "Run out-of-process UI tests" step runs it: no goldens (machine-sensitive
# pixels) and no [slow] screen sweeps (nightly). tests/shell/test_land_gate.bats
# fails when the two invocations drift apart. Headless, so no window or sound
# reaches the desktop; one pool slot, since the cases boot one app at a time.
UI_CI_PYTEST_ARGS := tests/ui/ -v --ignore=tests/ui/test_screens.py -m "not slow"
# UI_TESTS narrows the slice to some files (land-gate passes the ones a change
# reaches, scripts/gate_select.py); the rest of CI's arguments still apply.
UI_TESTS ?=
UI_CI_PYTEST_RUN = $(if $(strip $(UI_TESTS)),$(UI_TESTS) $(filter-out tests/ui/,$(UI_CI_PYTEST_ARGS)),$(UI_CI_PYTEST_ARGS))

test-ui-ci:
	$(ECHO) "$(CYAN)$(BOLD)Running out-of-process UI tests, CI's slice (pytest $(UI_CI_PYTEST_RUN))...$(RESET)"
	@if [ ! -x "$(VENV_PYTHON)" ]; then \
		echo "$(RED)$(BOLD)✗ Python venv not found — run 'make venv-setup' first$(RESET)"; \
		exit 1; \
	fi
	@if [ ! -x "$(BIN_DIR)/helix-screen" ]; then \
		echo "$(RED)$(BOLD)✗ $(BIN_DIR)/helix-screen not built — run 'make' first$(RESET)"; \
		exit 1; \
	fi
	@START_TIME=$$(date +%s); \
	HELIX_HEADLESS=1 SDL_VIDEODRIVER=dummy scripts/helix-claim hold -n 1 -- \
		$(VENV_PYTHON) -m pytest $(UI_CI_PYTEST_RUN); \
	$(call report_test_result,Out-of-process UI tests (CI slice))

# Moonraker Plugin Tests (pytest, moonraker-plugin/tests/)
# The plugin runs inside Moonraker on the printer, so nothing in the C++ suite
# reaches it -- these are its only coverage. They need no binary and no printer;
# the Moonraker component surface is mocked in the test file.

test-plugin:
	$(ECHO) "$(CYAN)$(BOLD)Running Moonraker plugin tests (pytest, moonraker-plugin/tests/)...$(RESET)"
	@if [ ! -x "$(VENV_PYTHON)" ]; then \
		echo "$(RED)$(BOLD)✗ Python venv not found — run 'make venv-setup' first$(RESET)"; \
		exit 1; \
	fi
	@START_TIME=$$(date +%s); \
	$(VENV_PYTHON) -m pytest moonraker-plugin/tests/ -v; \
	$(call report_test_result,Moonraker plugin tests)

# The script-side tooling's pytest suite, as quality.yml's "Run Python script
# tests" step runs it. PYTHON_TESTS narrows it to some files (land-gate does,
# for a change to C++ source alone).
PYTHON_TESTS ?= tests/python/
# The suite runs across pytest-xdist workers. PYTEST_JOBS sets their number;
# empty takes it from the machine's job pool: helix-claim hold, which inside a
# recipe never blocks, counts this recipe's own slot as the first and adds what
# is free, up to PYTEST_JOBS_MAX. With no pool (no jobpool, or JOBPOOL=0) it is
# 4. A count of 1 runs the suite in one process, as one xdist worker is slower
# than none; so do PYTEST_JOBS=1 and a venv without xdist (with a hint).
PYTEST_JOBS ?=
PYTEST_JOBS_MAX ?= 8
test-python:
	$(ECHO) "$(CYAN)$(BOLD)Running Python script tests (pytest, tests/python/)...$(RESET)"
	@if [ ! -x "$(VENV_PYTHON)" ]; then \
		echo "$(RED)$(BOLD)✗ Python venv not found — run 'make venv-setup' first$(RESET)"; \
		exit 1; \
	fi
	@START_TIME=$$(date +%s); \
	if [ "$(PYTEST_JOBS)" = 1 ]; then \
		$(VENV_PYTHON) -m pytest $(PYTHON_TESTS) -v --tb=short; \
	elif ! $(VENV_PYTHON) -c 'import xdist' 2>/dev/null; then \
		echo "$(YELLOW)⚠ pytest-xdist is not in the venv, so the suite runs serially: make venv-setup installs it$(RESET)"; \
		$(VENV_PYTHON) -m pytest $(PYTHON_TESTS) -v --tb=short; \
	elif [ -n "$(PYTEST_JOBS)" ]; then \
		$(VENV_PYTHON) -m pytest -n $(PYTEST_JOBS) $(PYTHON_TESTS) -v --tb=short; \
	else \
		scripts/helix-claim hold -n $(PYTEST_JOBS_MAX) --fallback 4 -- \
			sh -c 'if [ "$$JOBPOOL_SLOTS" -gt 1 ]; then exec "$$0" -m pytest -n "$$JOBPOOL_SLOTS" "$$@"; fi; exec "$$0" -m pytest "$$@"' \
			$(VENV_PYTHON) $(PYTHON_TESTS) -v --tb=short; \
	fi; \
	$(call report_test_result,Python script tests)

# Convenience Test Targets - Run tests by component

# Run tests with per-test timing (shows slow tests)
test-verbose: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running tests with timing...$(RESET)"
	$(Q)$(call run_snapshot,$(TEST_BIN)) $(call timeout_run,$(SUITE_TIMEOUT)) "$${helix_run_bin:-$(TEST_BIN)}" --durations yes --use-colour yes

# Run UI-related tests
test-ui: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running UI tests...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	$(call timeout_run,$(TEST_TIMEOUT)) "$${helix_run_bin:-$(TEST_BIN)}" "[navigation],[theme],[wizard]"; \
	$(call report_test_result,UI tests)

# List all available test tags
test-list-tags: test-build
	$(ECHO) "$(CYAN)$(BOLD)Available test tags:$(RESET)"
	$(Q)$(TEST_BIN) --list-tags

# List all test cases
test-list: test-build
	$(Q)$(TEST_BIN) --list-tests

# Test Timing and Performance Targets
# Use these targets to identify slow tests and optimize test runtime.
# Tests tagged [slow] are excluded from test-fast for quick iteration.

# Run only fast tests in PARALLEL (skip hidden and slow tests) - for quick iteration
# Target: <15s total runtime for rapid development feedback with parallelism
test-fast: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running fast tests in parallel (skipping [slow] and hidden)...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	$(call run_tests_parallel,"~[.] ~[slow]"); \
	END_TIME=$$(date +%s); \
	DURATION=$$((END_TIME - START_TIME)); \
	echo "$(GREEN)$(BOLD)✓ Fast tests passed in $${DURATION}s$(RESET)"

# The [slow] tier sharded, then its [serial] members in one process.
# Exits non-zero through the recipe when either tier fails.
define run_slow_tiers
	echo "$(CYAN)$(BOLD)Running [slow] tests in $(SLOW_SHARDS) shards...$(RESET)"; \
	$(call run_tests_parallel,"[slow] ~[serial]",$(SLOW_SHARDS),$(SLOW_ORDER)); \
	echo "$(CYAN)$(BOLD)Running [slow][serial] tests sequentially...$(RESET)"; \
	$(call run_serial_slow,"[slow][serial]" --allow-running-no-tests)
endef

# Run only slow tests - for thorough validation before commit. Under
# TEST_SELECT_CHANGED, only the [slow] cases the change reaches.
test-slow: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running slow tests only...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	$(call select_cases,[slow] ~[serial],slow); \
	case $$sel_verdict in \
		FULL) $(call run_slow_tiers) ;; \
		*) slow_file=$$sel_file; slow_verdict=$$sel_verdict; \
		   $(call select_cases,[slow][serial],slow-serial); \
		   if [ "$$slow_verdict" = SELECT ]; then \
		       sel_file=$$slow_file; sel_count=$$(wc -l <"$$sel_file"); \
		       sel_shards=$$(( sel_count < $(SLOW_SHARDS) ? sel_count : $(SLOW_SHARDS) )); \
		       export sel_file sel_shards; \
		       $(call run_tests_parallel,-f $$sel_file,$$sel_shards,$(SLOW_ORDER)); \
		       $(call check_selected_ran); \
		   fi; \
		   if [ "$$sel_verdict" = SELECT ]; then \
		       $(call run_serial_slow,-f "$$sel_file"); \
		   else true; fi ;; \
	esac; \
	$(call report_test_result,Slow tests)

# Run only eventloop tests - hv::EventLoop network tests (very slow, 5-10 min)
# These are the slowest tests due to WebSocket connection/disconnection cycles
test-eventloop: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running eventloop tests only (this will take 5-10 minutes)...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	"$${helix_run_bin:-$(TEST_BIN)}" "[eventloop]" "~[.]"; \
	$(call report_test_result,EventLoop tests)

# Smoke test - minimal critical tests for quick validation (<30s)
# Use during rapid iteration to catch obvious regressions
test-smoke: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running smoke tests (minimal critical subset)...$(RESET)"
	@$(call run_snapshot,$(TEST_BIN)) START_TIME=$$(date +%s); \
	"$${helix_run_bin:-$(TEST_BIN)}" "[config],[navigation],[ui_theme],[parser]" "~[slow]" "~[.]"; \
	$(call report_test_result,Smoke tests)

# Slow Test Candidates (>500ms) - Tag with [slow] incrementally
# Based on timing analysis, these tests are candidates for [slow] tagging:
#
# Connection retry tests (~5s each):
#   - test_moonraker_client.cpp: "Multiple rapid retries all work correctly"
#   - test_moonraker_client.cpp: "Moonraker connection retries work correctly"
#
# Mock print simulation tests (~2-4s each):
#   - test_mock_print_simulation.cpp: All phase behavior tests
#   - test_mock_print_simulation.cpp: Progress and layer tracking tests
#
# To tag a test as slow, add [slow] to its tags:
#   TEST_CASE("My slow test", "[feature][slow]") { ... }
#

# Unified test binary - uses automatic app object discovery
# No more manual dependency lists! New source files are automatically included.
# If you get linker errors, check if the file needs to be excluded (TEST_APP_OBJS filter).
# Two-phase build for $(TEST_BIN) to handle unlimited -j detection
# Phase 1: No deps - check for unlimited -j and re-invoke if needed
# Phase 2: Normal deps and linking (when _PARALLEL_GUARD is set)
#
# Same three-way handling as the main build (mk/rules.mk `all:`), and for the
# same reason. Forcing -j$(NPROC) unconditionally would discard an explicit bound
# (`make test -j6` would still run -j32), which multiplies when several sessions
# share one checkout.
#
# A bounded -jN puts a --jobserver-auth entry in MAKEFLAGS. `exec` replaces the
# process image but KEEPS open file descriptors, so the jobserver FDs survive and
# re-invoking without -j inherits the caller's limit instead of overriding it.
# An explicit -j$(JOBS) is only correct for the other two cases: unlimited `-j`
# (a 'j' in MAKEFLAGS with no jobserver), and no -j at all — the latter because
# exec'ing with neither would leave Phase 2 at -j1, building hundreds of files
# serially.
ifndef _PARALLEL_GUARD
$(TEST_BIN): FORCE | prune-orphan-test-objs translation-packs
	@# Phase 1 has no object prerequisites, so this is the last point at which
	@# a toolchain swap can still be caught before test objects compile.
	$(check-toolchain-change)
	@if echo "$(MAKEFLAGS)" | grep -q 'jobserver'; then \
		exec $(BUILD_LOCK_EXEC) $(MAKE) _PARALLEL_GUARD=1 --no-print-directory $@; \
	else \
		j=$(JOBS_SH); \
		if echo "$(MAKEFLAGS)" | grep -q 'j'; then \
			echo ""; \
			printf '\033[1;33m⚠️  make -j (unlimited) detected - auto-fixing to -j%s\033[0m\n' "$$j"; \
			echo ""; \
		fi; \
		exec $(BUILD_LOCK_EXEC) $(MAKE) _PARALLEL_GUARD=1 --no-print-directory -j"$$j" $@; \
	fi
else
# $(LIBHV_LIB) and $(LIBHV_JSON_HEADER) are prerequisites for the same reason
# $(TARGET) lists them (mk/rules.mk): libhv.a reaches the link through LDFLAGS,
# so without them nothing here ever evaluates the archive's own rule and a tree
# whose archive predates the current libhv patches links it silently. Both are
# filtered out of the command line — the archive is already in LDFLAGS, and
# repeating it changes link order. $(SDL2_LIB) is the same (empty with a system
# SDL2): the app's link builds it, and a tree that only runs tests never links
# the app.
TEST_LINK_INPUTS = $(TEST_CORE_DEPS) $(TEST_LVGL_DEPS) $(TEST_APP_OBJS) $(TEST_TOOL_OBJS) \
                   $(DNS_RESOLV_OBJ) $(TEST_EVDEV_OBJ) $(MOCK_OBJS) $(LV_MARKDOWN_OBJS) $(QUIRC_OBJS) $(MONOCYPHER_OBJS) $(VTERM_OBJS) \
                   $(LIBYUV_OBJS) $(LUA_OBJS) $(FONT_OBJS) $(OBJCPP_OBJS) \
                   $(SDL2_LIB) $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(TEST_PLATFORM_DEPS)

# The source tree this build compiles, measured once as this make starts and
# before anything compiles, so an edit saved mid-build is not recorded as
# built. Only the files the link is built from count (the objects' .d files,
# scripts/test_link_sources.py): an app-only source such as src/main.cpp is
# not in the binary, and a stamp covering it would warn that `make test`
# cannot fix. The link compiles it in (tests/test_helpers/stale_binary_check.h).
ifneq ($(filter $(TEST_BIN),$(MAKECMDGOALS)),)
TEST_STAMP_MKDIR := $(shell mkdir -p $(TEST_STAMP_DIR))
$(file >$(TEST_STAMP_BASE).stamp-objs,$(filter %.o,$(TEST_LINK_INPUTS)))
TEST_TREE_STAMP_AT_START := $(shell python3 scripts/test_link_sources.py $(OBJ_DIR) \
    < $(TEST_STAMP_BASE).stamp-objs > $(TEST_STAMP_BASE).stamp-paths.next 2>/dev/null && \
    scripts/tree_stamp.sh --paths $(TEST_STAMP_BASE).stamp-paths.next 2>/dev/null)
endif

$(TEST_BIN): $(TEST_LINK_INPUTS)
	$(call check_abi_unchanged)
	$(Q)mkdir -p $(BIN_DIR)
	$(ECHO) "$(MAGENTA)$(BOLD)[LD]$(RESET) helix-tests"
	@# The object list goes through a response file: inline, the recipe line
	@# exceeds Linux's 128 KB per-argument limit once object paths grow (the
	@# ASAN build's do), and bash refuses it with "Argument list too long".
	$(file >$(OBJ_DIR)/$(notdir $@).objs,$(filter-out %.a %.h %.hh %.hpp %.hxx,$(sort $^)) $(TEST_STAMP_BASE).tree-stamp.o)
	@# Compile in the stamp taken as this make started, and the list of files it
	@# covers, which the binary re-measures at startup. A list that is not a
	@# prerequisite never forces a relink by itself.
	$(Q)stamp='$(TEST_TREE_STAMP_AT_START)'; \
	cp -f $(TEST_STAMP_BASE).stamp-paths.next $(TEST_STAMP_BASE).stamp-paths 2>/dev/null || stamp=unknown; \
	printf 'const char helix_build_tree_stamp[] = "%s";\nconst char helix_build_tree_stamp_paths[] = "%s";\n' \
		"$${stamp:-unknown}" "$(TEST_STAMP_BASE).stamp-paths" > $(TEST_STAMP_BASE).tree-stamp.c && \
	$(CC) $(CFLAGS) -c $(TEST_STAMP_BASE).tree-stamp.c -o $(TEST_STAMP_BASE).tree-stamp.o
	$(Q)$(call atomic-link,$(CXX) $(CXXFLAGS) @$(OBJ_DIR)/$(notdir $@).objs,$(LDFLAGS)) || { \
		echo "$(RED)$(BOLD)✗ Test linking failed!$(RESET)"; \
		exit 1; \
	}
	@# A source saved while this make compiled may or may not be in the binary.
	@# Its stamp names the tree as the build started, so the binary warns; dating
	@# the binary back makes the next `make test` relink and re-stamp it.
	$(Q)now=$$(scripts/tree_stamp.sh --paths $(TEST_STAMP_BASE).stamp-paths 2>/dev/null); \
	if [ -n '$(TEST_TREE_STAMP_AT_START)' ] && [ "$$now" != '$(TEST_TREE_STAMP_AT_START)' ]; then \
		touch -t 200001010000 $@; \
		echo "$(YELLOW)⚠ sources changed during the build: the next make test relinks helix-tests$(RESET)"; \
	fi
	$(ECHO) "$(GREEN)✓ Unit test binary ready$(RESET)"
endif

# FORCE pattern - ensures Phase 1 always runs for dependency re-evaluation
# Without this, make would skip Phase 1 entirely when the binary exists,
# never reaching Phase 2 where real dependencies (.d files) are checked.
.PHONY: FORCE
FORCE:

# The compiler and flags of each tests/ object rule, without -c and -o; $(1)
# takes what the recipe adds and its .ccj leaves out. mk/rules.mk explains the
# shape, and print-compile-command (Makefile) prints these for a tests/ source.
# Debug info for the test binary's own objects (tests/, its mocks and
# fixtures, Catch2): -g1, which keeps function names and line tables (clang
# reads it as -gline-tables-only), so a failing assertion and a crash still
# resolve to file and line, at a fraction of -g2's DWARF. Those objects are
# about 70% of the test link's bytes. The app objects the test binary links
# are the app's own, and keep DBGLEVEL. A DBGLEVEL given on the command line
# or in the environment (CI's DBGLEVEL=0, `make test-build DBGLEVEL=2`) sets
# every object's level, and these flags then add nothing.
ifeq ($(origin DBGLEVEL),file)
TEST_DBGLEVEL ?= 1
endif
TEST_DBG_FLAGS = $(if $(TEST_DBGLEVEL),-g$(TEST_DBGLEVEL))
TEST_COMPILE = $(CXX) $(CXXFLAGS) $(TEST_DBG_FLAGS) $(1) $(FORCED_INCLUDE) -I$(TEST_DIR) $(INCLUDES) $(LV_CONF)
TEST_APP_COMPILE = $(CXX) $(CXXFLAGS) $(TEST_DBG_FLAGS) $(1) $(FORCED_INCLUDE) -I$(TEST_DIR) -I$(TEST_UNIT_DIR)/application $(INCLUDES) $(LV_CONF)
TEST_MOCK_COMPILE = $(CXX) $(CXXFLAGS) $(TEST_DBG_FLAGS) $(1) $(FORCED_INCLUDE) -I$(TEST_MOCK_DIR) $(INCLUDES) $(LV_CONF)
TEST_MAIN_COMPILE = $(CXX) $(CXXFLAGS) $(TEST_DBG_FLAGS) $(1) -I$(TEST_DIR)
CATCH2_COMPILE = $(CXX) $(CXXFLAGS) $(TEST_DBG_FLAGS) $(1)

# Compile test main (Catch2 runner)
# Note: No DEPFLAGS for Catch2 infrastructure - rarely changes
$(TEST_MAIN_OBJ): $(TEST_DIR)/test_main.cpp $(TEST_DIR)/test_helpers/stale_binary_check.h $(TEST_DIR)/test_helpers/test_sandbox.h $(ABI_STAMP) $(FLAGS_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[TEST-MAIN]$(RESET) $<"
	$(Q)$(call TEST_MAIN_COMPILE) -c $< -o $@

# Compile Catch2 amalgamated source
# Note: No DEPFLAGS - this is third-party code that never changes
$(CATCH2_OBJ): $(TEST_DIR)/catch_amalgamated.cpp $(FLAGS_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[CATCH2]$(RESET) $<"
	$(Q)$(call CATCH2_COMPILE) -c $< -o $@

# Test compile rules depend on libhv-generated headers ($(LIBHV_JSON_HEADER))
# and the LVGL patch stamp so a fresh `make test-asan` / `make test-tsan` (without a prior
# `make`) triggers libhv-build before any .cpp that includes hv/json.hpp.
#
# Compile UI test utilities
# Uses DEPFLAGS to track header dependencies
$(UI_TEST_UTILS_OBJ): $(TEST_DIR)/ui_test_utils.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(CYAN)[UI-TEST]$(RESET) $<"
	$(Q)$(call TEST_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_COMPILE),$<,$@)

# Compile LVGL test fixture (shared base class for UI tests)
# Uses DEPFLAGS to track header dependencies
$(LVGL_TEST_FIXTURE_OBJ): $(TEST_DIR)/lvgl_test_fixture.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(CYAN)[LVGL-FIXTURE]$(RESET) $<"
	$(Q)$(call TEST_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_COMPILE),$<,$@)

# Compile HelixScreen test fixture (base class that resets process singletons)
# Uses DEPFLAGS to track header dependencies
$(HELIX_TEST_FIXTURE_OBJ): $(TEST_DIR)/helix_test_fixture.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(CYAN)[HELIX-FIXTURE]$(RESET) $<"
	$(Q)$(call TEST_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_COMPILE),$<,$@)

# Compile test fixtures (reusable fixtures with mock initialization helpers)
# Uses DEPFLAGS to track header dependencies
$(TEST_FIXTURES_OBJ): $(TEST_DIR)/test_fixtures.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(CYAN)[TEST-FIXTURE]$(RESET) $<"
	$(Q)$(call TEST_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_COMPILE),$<,$@)

# Compile LVGL UI test fixture (full UI integration test fixture)
# Uses DEPFLAGS to track header dependencies
# Emits .ccj fragment for incremental compile_commands.json generation
$(LVGL_UI_TEST_FIXTURE_OBJ): $(TEST_DIR)/lvgl_ui_test_fixture.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(CYAN)[UI-FIXTURE]$(RESET) $<"
	$(Q)$(call TEST_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_COMPILE),$<,$@)

# Warnings promoted to errors for TEST code only.
#
# -Wtype-limits is already on via -Wextra, and GCC was already reporting
# "comparison of unsigned expression in '>= 0' is always true" in every build.
# Nobody reads a warning in a 900-file build log, so three vacuous assertions
# sat in the suite: test_gcode_streaming_controller.cpp:379 asserted that a
# size_t was >= 0 in a section named "respond_to_memory_pressure reduces cache",
# which passes even if the call does nothing.
#
# Scoped to tests/ rather than the whole tree deliberately: in production an
# always-true comparison is usually a defensive bound worth keeping, while in a
# test it is an assertion that cannot fail.
TEST_WARN_FLAGS := -Werror=type-limits

# Compile test sources
# Uses DEPFLAGS to track header dependencies for incremental rebuilds
# Emits .ccj fragment for incremental compile_commands.json generation
$(OBJ_DIR)/tests/%.o: $(TEST_UNIT_DIR)/%.cpp lv_conf.h $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[TEST]$(RESET) $<"
	$(Q)$(call TEST_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_COMPILE),$<,$@)

# Compile application subdirectory test sources
# Emits .ccj fragment for incremental compile_commands.json generation
$(OBJ_DIR)/tests/application/%.o: $(TEST_UNIT_DIR)/application/%.cpp lv_conf.h $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[TEST-APP]$(RESET) $<"
	$(Q)$(call TEST_APP_COMPILE,$(TEST_WARN_FLAGS) $(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_APP_COMPILE),$<,$@)

# Compile libhv dns_resolv.c for test_dns_resolver
# rules.mk makes dns_resolv.c depend on PATCHES_STAMP, which creates it.
# LIBHV_LIB orders this after libhv's build, which is what generates the
# hconfig.h that $(LIBHV_INC) pulls in; without it a parallel build can read
# the header while configure is still writing it.
$(DNS_RESOLV_OBJ): $(LIBHV_DIR)/base/dns_resolv.c $(LIBHV_LIB)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[TEST-C]$(RESET) $<"
	$(Q)$(CC) $(CFLAGS) -I$(LIBHV_DIR)/base $(LIBHV_INC) -c $< -o $@

$(OBJ_DIR)/tests/lv_evdev_under_test.o: $(LVGL_DIR)/src/drivers/evdev/lv_evdev.c lv_conf.h $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[TEST-C]$(RESET) $<"
	$(Q)$(call LVGL_C_COMPILE) -DHELIX_TEST_EVDEV -c $< -o $@

# Compile mock sources
# Uses DEPFLAGS to track header dependencies
# Emits .ccj fragment for incremental compile_commands.json generation
$(OBJ_DIR)/tests/mocks/%.o: $(TEST_MOCK_DIR)/%.cpp lv_conf.h $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) | $(PATCH_MARKER_STAMP)
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(YELLOW)[MOCK]$(RESET) $<"
	$(Q)$(call TEST_MOCK_COMPILE,$(DEPFLAGS)) -c $< -o $@
	$(call emit-compile-command,$(call TEST_MOCK_COMPILE),$<,$@)

# Sanitizer Targets (Memory Safety Testing)
# These targets rebuild the test binary with sanitizers enabled for detecting:
# - ASAN: Memory leaks, use-after-free, buffer overflows
# - TSAN: Data races, deadlocks, thread safety issues
#
# Note: Sanitizer builds are slower and use more memory.
# Results are printed to stderr with detailed stack traces.

# Sanitizer flags
ASAN_FLAGS := -fsanitize=address -fno-omit-frame-pointer -g
TSAN_FLAGS := -fsanitize=thread -fno-omit-frame-pointer -g

# Sanitizer builds get their own object tree.
#
# Instrumented .o files must never land on top of the ordinary ones: the next
# plain `make test` would die at link with "undefined reference to __asan_init"
# from files the user never touched. Separate trees make the collision
# impossible, and the builds do not invalidate each other, so switching between
# them is incremental.
ASAN_OBJ_DIR := $(BUILD_DIR)/obj-asan
TSAN_OBJ_DIR := $(BUILD_DIR)/obj-tsan

# Overrides handed to the sanitizer sub-makes. Passed as command-line variables
# so they beat the `:=` assignments in the top-level Makefile. BIN_DIR is left
# shared deliberately — the binaries already have distinct names, and keeping it
# stable means $(TEST_ASAN_BIN) resolves to the same path in both makes.
# ASan instruments the submodules too: a freed widget is nearly always read inside
# LVGL's own C, which an uninstrumented build never reports.
# LIBHV_SANITIZE_FLAGS builds the flavour's own instrumented libhv (Makefile,
# LIBHV_FLAVOUR). The link takes libhv from LDFLAGS, not from its prerequisites,
# and a command-line LDFLAGS replaces the sub-make's own, so sanitizer_ldflags
# swaps the plain archive in this make's LDFLAGS for the flavour's.
# $(call sanitizer_ldflags,<sanitizer flags>)
sanitizer_ldflags = $(if $(LIBHV_LIB),$(patsubst $(LIBHV_LIB),$(call libhv_archive,$(1)),$(LDFLAGS)),$(LDFLAGS)) $(1)
ASAN_MAKE_OVERRIDES := OBJ_DIR=$(ASAN_OBJ_DIR) \
	CXXFLAGS='$(CXXFLAGS) $(ASAN_FLAGS)' LDFLAGS='$(call sanitizer_ldflags,$(ASAN_FLAGS))' \
	SUBMODULE_CFLAGS='$(SUBMODULE_CFLAGS) $(ASAN_FLAGS)' \
	SUBMODULE_CXXFLAGS='$(SUBMODULE_CXXFLAGS) $(ASAN_FLAGS)' \
	LIBHV_SANITIZE_FLAGS='$(ASAN_FLAGS)'
# TSan also instruments the submodules. LVGL's draw-task handshake is C atomics in
# lv_draw.c and lv_draw_sw.c; left uninstrumented, TSan sees none of that ordering
# but still sees the memcpy and free interceptors either side of it, and reports
# the render thread's read of a task against the main thread freeing it.
TSAN_MAKE_OVERRIDES := OBJ_DIR=$(TSAN_OBJ_DIR) \
	CXXFLAGS='$(CXXFLAGS) $(TSAN_FLAGS)' LDFLAGS='$(call sanitizer_ldflags,$(TSAN_FLAGS))' \
	SUBMODULE_CFLAGS='$(SUBMODULE_CFLAGS) $(TSAN_FLAGS)' \
	SUBMODULE_CXXFLAGS='$(SUBMODULE_CXXFLAGS) $(TSAN_FLAGS)' \
	LIBHV_SANITIZE_FLAGS='$(TSAN_FLAGS)'

# Patterns that mean "the sanitizer reported something". Kept as variables so
# the four sanitizer recipes share one definition. No commas — these are passed
# as $(call) arguments.
# LeakSanitizer is deliberately NOT in this pattern. Leaks are gated separately by
# scripts/check_asan_leaks.py against a shrink-only baseline, because the suite
# leaves widgets and subjects alive on purpose — freeing them means close-time
# teardown (prestonbrown/helixscreen#1246), not a one-line fix. An ASan error is a
# real memory bug and stays fatal here; a leak is measured against the baseline.
# Working that baseline down is tracked in prestonbrown/helixscreen#1279.
ASAN_REPORT_RE := ERROR: AddressSanitizer
TSAN_REPORT_RE := (WARNING|ERROR): ThreadSanitizer
# Where a sanitizer run tees its output and reads its verdict back from. The test
# host gives each of its jobs a file of its own on the make command line: two
# jobs at once in one container, one per tree, would else write over each
# other's report and read each other's verdict. CI runs one sanitizer job per
# runner and takes the defaults, which the nightly workflow then uploads.
TSAN_REPORT_FILE ?= /tmp/tsan_output.txt
ASAN_REPORT_FILE ?= /tmp/asan_output.txt

# Report the result of the immediately-preceding sanitizer run, FAILING the
# recipe if the sanitizer said anything. Captures $$? as its first action, so it
# MUST directly follow the run, and the run MUST be under `set -o pipefail`.
#
# Two independent checks, because neither alone is sufficient:
#
#   - Exit status alone misses reports from forked children. The [subprocess]
#     crash-handler tests fork, and a child killed by ASan leaves the parent
#     free to exit 0 — that is how eight stack-buffer-underflow reports rode
#     along in a "passing" run.
#   - Grepping the log alone misses an ordinary Catch2 assertion failure, which
#     produces no sanitizer report at all.
#
# `set -o pipefail` at the call site is what makes the status meaningful in the
# first place. Make runs recipes under bash WITHOUT pipefail, so a pipeline into
# tee otherwise yields tee's status, which is always 0. Combined with an
# unconditional "✓ complete" banner on the next line, that made these gates
# incapable of reporting red: the 2026-08-14 nightly logged ten
# "ERROR: AddressSanitizer" reports and was still reported green.
#
# Note on halt_on_error=0: it only affects RECOVERABLE errors, which need
# -fsanitize-recover=address at compile time. We do not build with that, so
# every finding is fatal and the run stops at the first one in the parent
# process. The option is left in place as documentation of intent, but do not
# read it as "this run collected every finding".
#
# Args: $(1) = human label, $(2) = output file, $(3) = report regex.
define report_sanitizer_result
	SAN_RC=$$?; \
	if grep -qE '$(3)' "$(2)" 2>/dev/null; then \
		echo "$(RED)$(BOLD)✗ $(1) FAILED — $$(grep -cE '$(3)' "$(2)") sanitizer report(s) in $(2)$(RESET)"; \
		grep -nE '$(3)' "$(2)" | head -20 | sed 's/^/     /'; \
		exit 1; \
	fi; \
	if [ $$SAN_RC -ne 0 ]; then \
		echo "$(RED)$(BOLD)✗ $(1) FAILED (exit $$SAN_RC) — see $(2)$(RESET)"; \
		exit $$SAN_RC; \
	fi; \
	echo "$(GREEN)$(BOLD)✓ $(1) clean — no sanitizer reports$(RESET)"
endef

# Runtime options for the sanitizer binaries. Defined once so the -one variants
# cannot drift from the full-suite ones — that drift is how test-tsan-one ended
# up running without the suppressions file.
#
# allocator_may_return_null=1 makes an oversized request return NULL, which is
# what a real allocator does under exhaustion; the sanitizers' default is to
# report allocation-size-too-big and ABORT. The [ui_utils][l069] tests
# deliberately ask lv_malloc for SIZE_MAX-1 to prove set_owned_user_string()
# reports the failure instead of memcpy'ing into a null result, so the default
# aborted the whole run ~1000 lines in and hid everything after it. The cost is
# that a genuine overflow-driven huge allocation now returns NULL rather than
# raising here; every other error class is unaffected, and our own callers log
# the null.
#
# BOTH sanitizers need it — the option is shared runtime, not an ASan feature.
# TSan was left without it and died on that same test in the 2026-08-16 nightly,
# taking every test ordered after it down with it.
ASAN_RUN_OPTIONS := detect_leaks=1:halt_on_error=0:allocator_may_return_null=1
TSAN_RUN_OPTIONS := halt_on_error=0 allocator_may_return_null=1 \
	suppressions=$(CURDIR)/tests/tsan_suppressions.txt

# Leaks still get DETECTED and printed (detect_leaks=1 above); exitcode=0 only stops
# them from setting the process exit status. That keeps the two verdicts separate:
# a non-zero exit now means a genuine failure — an ASan error, a crash, or a failed
# assertion — and never "the suite passed but leaked". Without this the gate would
# need to guess why the binary exited non-zero, which is how it got masked before.
LSAN_RUN_OPTIONS := exitcode=0

# AddressSanitizer test binary
TEST_ASAN_BIN := $(BIN_DIR)/helix-tests-asan

# ThreadSanitizer test binary
TEST_TSAN_BIN := $(BIN_DIR)/helix-tests-tsan

# The test binary is always a generic-host build: it links every backend's test
# TUs alongside the app objects, so the vendor AMS gates must be ON for the
# whole link even when the surrounding invocation zeroes them for a device
# target. Target-specific CXXFLAGS inherit to every prerequisite object and a
# later -D wins, so `make test HELIX_HAS_SNAPMAKER=0` still compiles.
# test-asan/test-tsan re-invoke make with TEST_BIN=<their binary>, so this line
# attaches to those targets too. `override` is what makes it survive there: the
# same invocation passes CXXFLAGS on the command line, and a command-line
# variable discards every makefile assignment to it without the keyword.
# print-compile-command (Makefile) adds TEST_BIN_CXXFLAGS to every tests/ source
# itself: it runs outside this target, where the inheritance does not reach.
TEST_BIN_CXXFLAGS := -DHELIX_HAS_ACE=1 -DHELIX_HAS_QIDI=1 -DHELIX_HAS_SNAPMAKER=1
$(TEST_BIN): override CXXFLAGS += $(TEST_BIN_CXXFLAGS)

# Run a sanitizer binary in Catch2 shards, $(3) at a time, each into
# $$shard_dir/<i>.log with its exit status in <i>.exit. The caller creates
# $$shard_dir and judges the results.
# Args: $(1) = env + binary, $(2) = test filter, $(3) = shard count, $(4) = concurrency.
define launch_sanitizer_shards
	for i in $$(seq 0 $$(($(3)-1))); do \
		while [ "$$(jobs -rp | wc -l)" -ge $(4) ]; do sleep 1; done; \
		( $(1) "$(2)" --shard-count $(3) --shard-index $$i > "$$shard_dir/$$i.log" 2>&1; \
		  echo $$? > "$$shard_dir/$$i.exit" ) & \
	done; \
	wait
endef

# Build and run tests with AddressSanitizer
# The sanitizer build alone. CI runs this as its own step so a slow build
# cannot eat the test budget, and a timeout names the phase that died.
test-asan-build:
	$(ECHO) "$(CYAN)$(BOLD)Building tests with AddressSanitizer...$(RESET)"
	@$(MAKE) $(ASAN_MAKE_OVERRIDES) TEST_BIN=$(TEST_ASAN_BIN) $(TEST_ASAN_BIN)

test-tsan-build:
	$(ECHO) "$(CYAN)$(BOLD)Building tests with ThreadSanitizer...$(RESET)"
	@$(MAKE) $(TSAN_MAKE_OVERRIDES) TEST_BIN=$(TEST_TSAN_BIN) $(TEST_TSAN_BIN)


# Sharded so a fatal report (a use-after-free aborts whatever halt_on_error says)
# costs its own shard, not every case ordered after it (prestonbrown/helixscreen#1728).
# The count also decides which tests share a process, and so which test first
# allocates a process-scoped leak: scripts/asan_leak_baseline.txt is keyed to it.
ASAN_SHARDS ?= 16
# Each ASAN process carries its own shadow memory, as TSAN's do.
ASAN_SHARD_JOBS ?= $(shell n=$$(nproc 2>/dev/null || echo 4); if [ $$n -gt 16 ]; then echo 16; else echo $$n; fi)
ASAN_FILTER ?= ~[.]

test-asan: test-asan-build
	$(ECHO) "$(CYAN)$(BOLD)Running tests with AddressSanitizer ($(ASAN_SHARDS) shards, $(ASAN_SHARD_JOBS) at a time, filter: $(ASAN_FILTER))...$(RESET)"
	@$(call run_snapshot,$(TEST_ASAN_BIN)) shard_dir=$$(mktemp -d "$(SHARD_ARTIFACT_ROOT)/asan-shards-XXXXXX"); \
	$(call launch_sanitizer_shards,ASAN_OPTIONS=$(ASAN_RUN_OPTIONS) LSAN_OPTIONS=$(LSAN_RUN_OPTIONS) "$${helix_run_bin:-$(TEST_ASAN_BIN)}",$(ASAN_FILTER),$(ASAN_SHARDS),$(ASAN_SHARD_JOBS)); \
	rc=0; \
	for i in $$(seq 0 $$(($(ASAN_SHARDS)-1))); do \
		ec=$$(cat "$$shard_dir/$$i.exit" 2>/dev/null | tr -d '[:space:]'); \
		echo "shard $$i: $$(grep -hE 'All tests passed|^test cases:' "$$shard_dir/$$i.log" | tail -1)"; \
		if [ "$$ec" != "0" ]; then \
			echo "$(RED)$(BOLD)✗ ASAN shard $$i exited $${ec:-nothing}$(RESET)"; \
			echo "  reproduce: $(TEST_ASAN_BIN) \"$(ASAN_FILTER)\" --shard-count $(ASAN_SHARDS) --shard-index $$i"; \
			rc=1; \
		fi; \
	done; \
	cat "$$shard_dir"/*.log > $(ASAN_REPORT_FILE) 2>/dev/null; \
	rm -rf "$$shard_dir"; \
	( exit $$rc ); \
	$(call report_sanitizer_result,ASAN,$(ASAN_REPORT_FILE),$(ASAN_REPORT_RE))
	@python3 scripts/check_asan_leaks.py \
	  --baseline scripts/asan_leak_baseline.txt $(ASAN_REPORT_FILE)

# Build and run tests with ThreadSanitizer
# Override TSAN_FILTER to change which tests run (default: all non-hidden)
TSAN_FILTER ?= ~[.]
# ThreadSanitizer runs sharded, and not only for speed. Unsharded, the run
# aborts inside TSan's own reporter roughly three times in four (#1293): a libhv
# event loop from an earlier test tears down during a later, server-less test,
# by which point the closing fd's creating thread has exited, so TSan's fd table
# yields kInvalidTid and ScopedReportBase::AddLocation indexes its thread
# registry out of bounds. That abort is upstream and unreachable by a
# suppression, because the CHECK fires while the report is still being built.
#
# Sharding removes the cross-test pairing that triggers it: measured 0 aborts
# across 32 shards, against 3 aborts in 4 unsharded runs of the same binary. It
# is also ~4x faster, and a shard that does trip it is cheap to re-run.
TSAN_SHARDS ?= 32
# Each TSAN process carries its own shadow memory, so cap concurrency on cores
# rather than launching every shard at once the way the non-sanitizer suite does.
TSAN_SHARD_JOBS ?= $(shell n=$$(nproc 2>/dev/null || echo 4); if [ $$n -gt 16 ]; then echo 16; else echo $$n; fi)
# A shard that dies on the upstream reporter abort is re-run, but ONLY when its
# log carries the CHECK and no sanitizer report at all. A shard that found a
# genuine race is never retried, so this cannot turn a real finding green.
# The abort is tied to which tests share a process, so an identical re-run
# repeats it: scripts/tsan_resplit_shard.sh re-runs the shard's tests split in
# two, then four, then eight pieces (one round per retry), and only the pieces
# that abort again go unchecked.
TSAN_SHARD_RETRIES ?= 3

test-tsan: test-tsan-build
	$(ECHO) "$(CYAN)$(BOLD)Running tests with ThreadSanitizer ($(TSAN_SHARDS) shards, $(TSAN_SHARD_JOBS) at a time, filter: $(TSAN_FILTER))...$(RESET)"
	@$(call run_snapshot,$(TEST_TSAN_BIN)) shard_dir=$$(mktemp -d "$(SHARD_ARTIFACT_ROOT)/tsan-shards-XXXXXX"); \
	inconclusive=""; \
	$(call launch_sanitizer_shards,TSAN_OPTIONS="$(TSAN_RUN_OPTIONS)" "$${helix_run_bin:-$(TEST_TSAN_BIN)}",$(TSAN_FILTER),$(TSAN_SHARDS),$(TSAN_SHARD_JOBS)); \
	rc=0; \
	for i in $$(seq 0 $$(($(TSAN_SHARDS)-1))); do \
		ec=$$(cat "$$shard_dir/$$i.exit" 2>/dev/null | tr -d '[:space:]'); \
		if [ -z "$$ec" ]; then \
			echo "$(RED)$(BOLD)✗ TSAN shard $$i produced no exit status$(RESET)"; rc=1; continue; \
		fi; \
		if [ "$$ec" = "0" ]; then continue; fi; \
		if grep -q 'CHECK failed' "$$shard_dir/$$i.log" 2>/dev/null && \
		   ! grep -qE '$(TSAN_REPORT_RE)' "$$shard_dir/$$i.log" 2>/dev/null; then \
			echo "$(YELLOW)⚠ TSAN shard $$i hit the upstream reporter abort (no findings); re-running it in smaller pieces$(RESET)"; \
			TSAN_OPTIONS="$(TSAN_RUN_OPTIONS)" scripts/tsan_resplit_shard.sh "$${helix_run_bin:-$(TEST_TSAN_BIN)}" "$(TSAN_FILTER)" \
				$(TSAN_SHARDS) $$i "$$shard_dir/$$i.log" $(TSAN_SHARD_RETRIES); \
			case $$? in \
				0) continue ;; \
				4) inconclusive="$$inconclusive $$i"; \
				   echo "$(YELLOW)$(BOLD)⚠ TSAN shard $$i: pieces still aborting after $(TSAN_SHARD_RETRIES) rounds; their tests went UNCHECKED (named in the log)$(RESET)"; \
				   continue ;; \
			esac; \
			echo "$(RED)$(BOLD)✗ TSAN shard $$i failed when re-run in pieces$(RESET)"; rc=1; continue; \
		fi; \
		echo "$(RED)$(BOLD)✗ TSAN shard $$i exited $$ec$(RESET)"; rc=$$ec; \
	done; \
	cat "$$shard_dir"/*.log > $(TSAN_REPORT_FILE) 2>/dev/null; \
	rm -rf "$$shard_dir"; \
	if [ -n "$$inconclusive" ]; then \
		echo "$(YELLOW)$(BOLD)⚠ TSAN: shard(s)$$inconclusive were INCONCLUSIVE (upstream reporter abort, see #1293).$(RESET)"; \
		echo "$(YELLOW)  The aborting pieces reported no race before dying, so nothing is being hidden -$(RESET)"; \
		echo "$(YELLOW)  but the tests the log names as UNCHECKED were not checked. Set TSAN_STRICT=1 to fail on this.$(RESET)"; \
		if [ -n "$(TSAN_STRICT)" ]; then rc=1; fi; \
	fi; \
	( exit $$rc ); \
	$(call report_sanitizer_result,TSAN,$(TSAN_REPORT_FILE),$(TSAN_REPORT_RE))

# Run specific test with ASAN (usage: make test-asan-one TEST="[streaming]")
# SEED=<n> runs it in Catch2's random order with that seed, so a crash that only
# a --order rand run reaches can be reproduced under ASAN.
test-asan-one: test-asan-build
	$(ECHO) "$(CYAN)$(BOLD)Running test '$(TEST)' with AddressSanitizer...$(RESET)"
	@$(call run_snapshot,$(TEST_ASAN_BIN)) set -o pipefail; \
	ASAN_OPTIONS=$(ASAN_RUN_OPTIONS) LSAN_OPTIONS=$(LSAN_RUN_OPTIONS) \
	  "$${helix_run_bin:-$(TEST_ASAN_BIN)}" "$(TEST)" $(if $(SEED),--order rand --rng-seed $(SEED)) 2>&1 | tee $(ASAN_REPORT_FILE); \
	$(call report_sanitizer_result,ASAN,$(ASAN_REPORT_FILE),$(ASAN_REPORT_RE))
# NOTE: no leak ratchet here. The baseline is pinned to the full-suite invocation
# above; a filtered run leaks a different population, so checking it would fail on
# a subset and pass on nothing useful.

# Run specific test with TSAN (usage: make test-tsan-one TEST="[streaming]")
test-tsan-one: test-tsan-build
	$(ECHO) "$(CYAN)$(BOLD)Running test '$(TEST)' with ThreadSanitizer...$(RESET)"
	@$(call run_snapshot,$(TEST_TSAN_BIN)) set -o pipefail; \
	TSAN_OPTIONS="$(TSAN_RUN_OPTIONS)" "$${helix_run_bin:-$(TEST_TSAN_BIN)}" "$(TEST)" 2>&1 | tee $(TSAN_REPORT_FILE); \
	$(call report_sanitizer_result,TSAN,$(TSAN_REPORT_FILE),$(TSAN_REPORT_RE))

# Clean sanitizer binaries
clean-sanitizers:
	$(ECHO) "$(YELLOW)Cleaning sanitizer binaries and object trees...$(RESET)"
	$(Q)rm -f $(TEST_ASAN_BIN) $(TEST_TSAN_BIN)
	$(Q)rm -rf $(ASAN_OBJ_DIR) $(TSAN_OBJ_DIR)
	$(Q)rm -rf $(APP_ASAN_BIN_DIR) $(APP_TSAN_BIN_DIR)
	$(Q)rm -rf $(APP_ASAN_OBJ_DIR) $(APP_TSAN_OBJ_DIR)
	$(Q)rm -f $(call libhv_archive,$(ASAN_FLAGS)) $(call libhv_archive,$(TSAN_FLAGS))
	$(Q)rm -rf $(BUILD_DIR)/libhv-objs$(call libhv_flavour,$(ASAN_FLAGS)) $(BUILD_DIR)/libhv-objs$(call libhv_flavour,$(TSAN_FLAGS))
	$(ECHO) "$(GREEN)✓ Sanitizer artifacts cleaned (normal build untouched)$(RESET)"

# App-level sanitizer runs: drive the real binary headlessly
# The targets above exercise helix-tests; these drive the actual app under
# a sanitizer, via scripts/screenshot.sh (--test mock data, private socket,
# recipe-driven navigation, no capture). The verdict reuses
# report_sanitizer_result - the same two-sided check the suite targets use
# (log grep for the report regex + exit status under pipefail) - because an
# app run has the same two blind spots: a report with exit 0 (at-exit abort
# after a successful drive) and a crash with no report.
#
# The drive runs at -vv: a sanitizer report is only actionable next to the
# app's own debug log, and screenshot.sh otherwise leaves the app at its
# default warn level, where nothing about the driven path is recorded.
#
# Usage:
#   make asan-app                          # RECIPE=help-qr, REPEAT=25
#   make tsan-app RECIPE=help-qr REPEAT=50

# The app binary gets its own BIN_DIR so a sanitizer build never replaces
# build/bin/helix-screen in place. OBJ_DIR is passed explicitly as
# well: BIN_DIR alone would relink whatever objects are already up to date,
# and those are uninstrumented (see the Makefile's SANITIZE block for the
# exact trap).
#
# These get their OWN object dirs rather than sharing the test targets'. The
# two ways of asking for a sanitizer do not produce interchangeable objects:
# SANITIZE=address is applied in mk/cross.mk after SUBMODULE_CFLAGS merge, so
# LVGL and helix-xml are instrumented too, and it strips _FORTIFY_SOURCE;
# ASAN_MAKE_OVERRIDES appends to CXXFLAGS only, adds -g, and reaches no
# submodule. One object dir for both would let make reuse the other spelling's
# objects on timestamp alone, and a run whose LVGL is uninstrumented is blind
# to exactly the draw-thread bugs these targets exist to find — while the
# instrumentation guard below still passes, because the app's own objects
# carry the symbols it greps for.
APP_ASAN_OBJ_DIR := $(BUILD_DIR)/obj-asan-app
APP_TSAN_OBJ_DIR := $(BUILD_DIR)/obj-tsan-app
APP_ASAN_BIN_DIR := $(BUILD_DIR)/bin-asan
APP_TSAN_BIN_DIR := $(BUILD_DIR)/bin-tsan
APP_ASAN_BIN := $(APP_ASAN_BIN_DIR)/helix-screen
APP_TSAN_BIN := $(APP_TSAN_BIN_DIR)/helix-screen

# Runtime options for the APP, not the suite: complete allocation stacks
# (the slow unwinder, affordable on a desktop, unlike mk/cross.mk's Pi
# default), first error fatal, no leak gate. Leak
# detection stays off because the app's panels/widgets/subjects are
# process-scoped by design and the real WiFi backend leaves an unjoined
# probe thread at exit. TSan takes the same shape plus the shared
# suppressions file; leak rules would belong in LSAN_OPTIONS, never in
# ASAN_OPTIONS:suppressions=.
APP_ASAN_OPTIONS ?= detect_leaks=0:abort_on_error=1:fast_unwind_on_malloc=0:print_stacktrace=1:halt_on_error=1
APP_TSAN_OPTIONS ?= detect_leaks=0:halt_on_error=1:abort_on_error=1:print_stacktrace=1:suppressions=$(CURDIR)/tests/tsan_suppressions.txt

RECIPE ?= help-qr
REPEAT ?= 25
# An instrumented shutdown flushes an at-exit sanitizer pass; give it room.
SAN_APP_SHUTDOWN_TIMEOUT ?= 30
SAN_PASS_RE := ^\[screenshot\] recipe pass [0-9]+/[0-9]+$$

# Assert that a run actually did what it claims: the binary is instrumented,
# and the recipe completed every requested pass. Each guard names itself and
# its fix - a run that exercised nothing must not read as a pass. Shared by
# asan-app and tsan-app.
#
# app_instrumentation_check runs BEFORE the drive (fail fast - an
# uninstrumented binary would otherwise burn a full run to conclude nothing).
# $(1) = label, $(2) = binary, $(3) = symbol substring.
define app_instrumentation_check
	if [ "$$(nm "$(2)" 2>/dev/null | grep -c '$(3)' || true)" -eq 0 ]; then \
		echo "$(RED)$(BOLD)✗ $(1) vacuity guard [instrumentation]: $(2) carries no $(3) symbols - not instrumented, so this run can prove nothing$(RESET)"; \
		echo "$(RED)  Fix: build with SANITIZE= and BOTH BIN_DIR= and OBJ_DIR= set; relinking up-to-date objects yields an uninstrumented binary$(RESET)"; \
		exit 1; \
	fi
endef

# app_pass_count_check runs AFTER the drive. $(1) = label, $(2) = run log,
# $(3) = expected pass count. "Reached the control socket" is not checked
# here: screenshot.sh hard-fails on a socket timeout or an app that exits
# before the socket appears, and the app's own exit status is propagated
# through its EXIT trap into this pipeline.
define app_pass_count_check
	passes=$$(grep -cE '$(SAN_PASS_RE)' "$(2)" 2>/dev/null || true); \
	if [ "$$passes" -ne "$(3)" ]; then \
		echo "$(RED)$(BOLD)✗ $(1) vacuity guard [pass count]: expected $(3) completed recipe passes, counted $$passes$(RESET)"; \
		echo "$(RED)  Fix: a pass only counts when every ctl step succeeded; the failed steps are named in $(2)$(RESET)"; \
		exit 1; \
	fi
endef

.PHONY: asan-app tsan-app
asan-app:
	$(ECHO) "$(CYAN)$(BOLD)Building the app with AddressSanitizer ($(APP_ASAN_BIN_DIR))...$(RESET)"
	@$(call build_lock_exec,$(APP_ASAN_OBJ_DIR),make asan-app) $(MAKE) SANITIZE=address BIN_DIR=$(APP_ASAN_BIN_DIR) OBJ_DIR=$(APP_ASAN_OBJ_DIR) $(APP_ASAN_BIN)
	@$(call app_instrumentation_check,asan-app,$(APP_ASAN_BIN),__asan)
	$(ECHO) "$(CYAN)$(BOLD)Driving the app under AddressSanitizer (recipe '$(RECIPE)', $(REPEAT) passes)...$(RESET)"
	@set -o pipefail; \
	rm -f /tmp/asan-app-run.log /tmp/asan-app-app.log; \
	ASAN_OPTIONS='$(APP_ASAN_OPTIONS)' scripts/screenshot.sh helix-screen asan-$(RECIPE) "$(RECIPE)" \
	  --binary-path "$(APP_ASAN_BIN)" --no-capture --repeat "$(REPEAT)" \
	  --log /tmp/asan-app-app.log --shutdown-timeout "$(SAN_APP_SHUTDOWN_TIMEOUT)" -vv 2>&1 | tee /tmp/asan-app-run.log; \
	$(call report_sanitizer_result,ASAN app,/tmp/asan-app-app.log,$(ASAN_REPORT_RE)); \
	$(call app_pass_count_check,asan-app,/tmp/asan-app-run.log,$(REPEAT))

tsan-app:
	$(ECHO) "$(CYAN)$(BOLD)Building the app with ThreadSanitizer ($(APP_TSAN_BIN_DIR))...$(RESET)"
	@$(call build_lock_exec,$(APP_TSAN_OBJ_DIR),make tsan-app) $(MAKE) SANITIZE=thread BIN_DIR=$(APP_TSAN_BIN_DIR) OBJ_DIR=$(APP_TSAN_OBJ_DIR) $(APP_TSAN_BIN)
	@$(call app_instrumentation_check,tsan-app,$(APP_TSAN_BIN),__tsan)
	$(ECHO) "$(CYAN)$(BOLD)Driving the app under ThreadSanitizer (recipe '$(RECIPE)', $(REPEAT) passes)...$(RESET)"
	@set -o pipefail; \
	rm -f /tmp/tsan-app-run.log /tmp/tsan-app-app.log; \
	TSAN_OPTIONS='$(APP_TSAN_OPTIONS)' scripts/screenshot.sh helix-screen tsan-$(RECIPE) "$(RECIPE)" \
	  --binary-path "$(APP_TSAN_BIN)" --no-capture --repeat "$(REPEAT)" \
	  --log /tmp/tsan-app-app.log --shutdown-timeout "$(SAN_APP_SHUTDOWN_TIMEOUT)" -vv 2>&1 | tee /tmp/tsan-app-run.log; \
	$(call report_sanitizer_result,TSAN app,/tmp/tsan-app-app.log,$(TSAN_REPORT_RE)); \
	$(call app_pass_count_check,tsan-app,/tmp/tsan-app-run.log,$(REPEAT))

# Test Help

.PHONY: help-test test-kiauh test-shell test-xml test-ui-pytest test-ui-ci test-plugin test-python test-serial test-hidden test-hidden-list test-asan test-asan-build test-tsan test-tsan-build test-asan-one test-tsan-one clean-sanitizers
help-test:
	@if [ -t 1 ] && [ -n "$(TERM)" ] && [ "$(TERM)" != "dumb" ]; then \
		B='$(BOLD)'; G='$(GREEN)'; Y='$(YELLOW)'; C='$(CYAN)'; X='$(RESET)'; \
	else \
		B=''; G=''; Y=''; C=''; X=''; \
	fi; \
	echo "$${B}Test Targets$${X}"; \
	echo ""; \
	echo "$${C}Main Test Targets:$${X}"; \
	echo "  $${G}t F='<filter>'$${X}       - Build, then run ONE tag or case (the inner loop)"; \
	echo "  $${G}test$${X}                 - Build tests (does not run)"; \
	echo "  $${G}unit-sweep$${X}           - C++ unit tests, sharded in PARALLEL"; \
	echo "  $${G}full-test-run$${X}        - unit-sweep + bats shell suite (the completion gate)"; \
	echo "  $${G}land-gate$${X}            - C++ in CI's 8-shard layout + bats + tests/ui + freshness (before landing)"; \
	echo "  $${G}test-run$${X}             - Signpost only: refuses, names the target that fits"; \
	echo "  $${G}test-serial$${X}          - Run tests sequentially (for debugging)"; \
	echo "  $${G}test-smoke$${X}           - Quick smoke test (~30s) for rapid iteration"; \
	echo "  $${G}test-all$${X}             - Run ALL tests in parallel (including slow)"; \
	echo "  $${G}test-slow$${X}            - Run only [slow] tagged tests"; \
	echo "  $${G}test-hidden$${X}          - Run the hidden set ([.]) serially from the repo root"; \
	echo "  $${G}test-hidden-list$${X}     - List the hidden set without running it"; \
	echo "  $${G}test-eventloop$${X}       - Run only [eventloop] tests (5-10 min)"; \
	echo "  $${G}test-verbose$${X}         - Run with per-test timing (sequential)"; \
	echo ""; \
	echo "$${C}Component Tests:$${X}"; \
	echo "  $${G}test-ui$${X}              - UI navigation, theme, wizard tests"; \
	echo "  $${G}test-xml$${X}             - helix-xml submodule suite (CMake+Unity)"; \
	echo "  $${G}test-shell$${X}           - Shell/installer tests (bats)"; \
	echo "  $${G}dev-timing$${X}           - Measured cost of every build and suite"; \
	echo "  $${G}test-plugin$${X}          - Moonraker plugin tests (pytest)"; \
	echo "  $${G}test-ui-ci$${X}           - Out-of-process UI tests, CI's slice (pytest)"; \
	echo "  $${G}test-python$${X}          - Python script tests (pytest, tests/python/)"; \
	echo ""; \
	echo "$${C}Geometry Tests:$${X}"; \
	echo ""; \
	echo "$${C}Discovery:$${X}"; \
	echo "  $${G}test-list$${X}            - List all test cases"; \
	echo "  $${G}test-list-tags$${X}       - List available test tags"; \
	echo ""; \
	echo "$${C}Sanitizers (Memory/Thread Safety):$${X}"; \
	echo "  $${G}test-asan$${X}            - Run all tests with AddressSanitizer"; \
	echo "  $${G}test-tsan$${X}            - Run all tests with ThreadSanitizer"; \
	echo "  $${G}test-asan-one TEST=X$${X} - Run specific test with ASAN"; \
	echo "  $${G}test-tsan-one TEST=X$${X} - Run specific test with TSAN"; \
	echo ""; \
	echo "$${C}Cleanup:$${X}"; \
	echo "  $${G}clean-tests$${X}          - Remove test build artifacts"; \
	echo "  $${G}clean-sanitizers$${X}     - Remove sanitizer test binaries"

# Test quality gates
#
# The suite being green says nothing about whether it would go red if the code
# broke. These four targets answer that question at increasing cost:
#
#   make check-tautology       instant  assertions that cannot fail (source)
#   make test-vacuous          seconds  assertions that cannot fail (real run)
#   make cov-diff              minutes  changed lines the suite never executes
#   make test-order-dependence minutes  tests that pass only because of what
#                                       ran before them
#   make mutate-diff           hours    changed lines no test actually detects
#
# Only the last one is an oracle. The first three are cheap screens that find
# the degenerate cases before you spend a build per hunk on the real question.

# One full --success report, shared by every gate that reads a run. Generating
# it costs a whole suite pass, so test-vacuous and test-order-dependence both
# consume this file rather than each producing their own.
SUITE_REPORT ?= $(BUILD_DIR)/suite-report.xml
# The report is one file description shared with every child a test forks, and
# Catch2's XML writer flushes after each element. A Catch2 assertion evaluated in
# a forked child therefore writes into the parent's report mid-element, so tests
# keep every assertion on the parent side of the fork (tests/CLAUDE.md).
VACUOUS_FILTER ?= ~[.]~[slow]
# Ratchet. May fall, never rise. Crash canaries and compile-time-only cases are
# exempted by name in scripts/vacuous_test_baseline.txt, not counted here.
# The nightly reads this through print-vacuous-max rather than repeating the
# number, so the gate cannot drift from the value the tree is held to.
VACUOUS_MAX ?= 0

.PHONY: print-vacuous-max
print-vacuous-max:
	@echo "$(VACUOUS_MAX)"

# Same reason as print-vacuous-max: the nightly produces its own report and must
# select the same cases this target does, or the two gates judge different runs.
.PHONY: print-vacuous-filter
print-vacuous-filter:
	@echo "$(VACUOUS_FILTER)"

# The run is a single unsharded process with its stdout discarded, so nothing
# about it is visible from outside except the report growing. run_suite_report.sh
# owns that: it prints where the run is, and stops it with the name of the case
# it is sitting in rather than letting every gate downstream wait on a suite
# that is not coming back. The nightly calls the same script.
.PHONY: suite-report
suite-report: test-build
	$(ECHO) "$(CYAN)$(BOLD)Running suite with per-assertion reporting...$(RESET)"
	$(Q)$(call run_snapshot,$(TEST_BIN)) scripts/run_suite_report.sh "$${helix_run_bin:-$(TEST_BIN)}" "$(VACUOUS_FILTER)" $(SUITE_REPORT)

.PHONY: test-vacuous
test-vacuous: suite-report
	$(Q)python3 scripts/check_vacuous_tests.py $(SUITE_REPORT) --max-allowed $(VACUOUS_MAX)

# A test that passes only because of what ran before it. Re-runs each source
# file's cases alone and compares against the full-suite result, so it costs
# one extra process per test file on top of the shared report.
# Zero, tree-wide, verified across 922 files. Keep it at 0: the class is
# closed and any new finding is a regression.
ORDER_DEP_MAX ?= 0
ORDER_DEP_JOBS ?= 8

.PHONY: test-order-dependence
test-order-dependence: suite-report
	$(Q)$(call run_snapshot,$(TEST_BIN)) python3 scripts/check_test_order_dependence.py $(SUITE_REPORT) --binary "$${helix_run_bin:-$(TEST_BIN)}" \
		--jobs $(ORDER_DEP_JOBS) --max-allowed $(ORDER_DEP_MAX)

# The suite in random order several times, in as many shards as the sweep cuts.
# A case that fails in some rounds and not others is named with the command that
# runs its shard again. Goes to the test host when one is configured, as
# mutate-diff does. FLAKE_ARGS passes anything else to scripts/flake_hunt.py.
FLAKE_RUNS ?= 6
FLAKE_SEED ?=
FLAKE_SHARDS ?= 216
FLAKE_AT_ONCE ?= 36
FLAKE_FILTER ?= ~[.] ~[slow]

.PHONY: flake-hunt
flake-hunt:
	$(Q)scripts/flake-hunt.sh --runs $(FLAKE_RUNS) --shards $(FLAKE_SHARDS) \
		--at-once $(FLAKE_AT_ONCE) --filter '$(FLAKE_FILTER)' \
		$(if $(FLAKE_SEED),--seed $(FLAKE_SEED)) $(FLAKE_ARGS)

.PHONY: check-tautology
check-tautology:
	$(Q)python3 scripts/check_test_tautology.py --max-allowed $(TAUTOLOGY_MAX)
	$(Q)python3 scripts/check_test_mirrors.py $(MIRROR_MAX_ARGS)

TAUTOLOGY_MAX ?= 0
# One ratchet per signal, so fixing one kind cannot buy slack for another. Each
# may fall, never rise; an unnamed signal (shadow-include, mirror-comment)
# allows 0. stub-logic is a branching stand-in for an object this file filters
# out of the test link.
MIRROR_MAX_REDEFINED_SYMBOL ?= 0
MIRROR_MAX_STUB_LOGIC ?= 0
MIRROR_MAX_ARGS = --max redefined-symbol=$(MIRROR_MAX_REDEFINED_SYMBOL) \
	--max stub-logic=$(MIRROR_MAX_STUB_LOGIC)

# diff coverage
# Its own object tree, so this never disturbs the normal build.
COV_FILTER ?= ~[.]~[slow]

# Its own binary NAME as well as its own object tree, matching TEST_ASAN_BIN.
# Without this the instrumented binary lands on build/bin/helix-tests and every
# later `make full-test-run` silently runs an instrumented build until something
# forces a relink.
TEST_COV_BIN := $(BIN_DIR)/helix-tests-cov

.PHONY: cov-build
cov-build:
	$(ECHO) "$(CYAN)$(BOLD)Building instrumented test binary (COVERAGE=1)...$(RESET)"
	$(Q)$(MAKE) COVERAGE=1 TEST_BIN=$(TEST_COV_BIN) $(TEST_COV_BIN)

.PHONY: cov-run
cov-run:
	$(ECHO) "$(CYAN)$(BOLD)Running suite to produce .gcda...$(RESET)"
	$(Q)find $(BUILD_DIR)/obj-cov -name '*.gcda' -delete 2>/dev/null || true
	$(Q)$(call run_snapshot,$(TEST_COV_BIN)) "$${helix_run_bin:-$(TEST_COV_BIN)}" "$(COV_FILTER)" >/dev/null 2>&1 || true
	$(ECHO) "  $$(find $(BUILD_DIR)/obj-cov -name '*.gcda' | wc -l) .gcda file(s)"

.PHONY: cov-diff
cov-diff: cov-build cov-run
	$(Q)python3 scripts/cov_diff.py $(COV_DIFF_ARGS)

# mutation
# Reverts each changed hunk in turn and looks for red. A src/ or include/ hunk
# costs a compile plus a link; a ui_xml/, assets/config/ or scripts/ hunk costs
# only its suite, since nothing has to be rebuilt to see it. Each changed file
# runs against its own tests (--tests-for, else the test files naming it, else
# --tests). It answers CLEAN only when it examined the whole change: a path it
# cannot mutate is reported NOT COVERED and the run exits 3. Capped at 30
# minutes (--release lifts it), and by default it mutates only what changed
# since the last commit a run proved (--whole-branch for all of it).
# scripts/mutate-diff.sh hands the run to the test host where this host cannot
# make the reflink copies parallel workers need (MUTATE_LOCAL=1 stays here).
.PHONY: mutate-diff
# `+` hands the jobserver's descriptors down, so the builds the gate runs join
# this make's job budget instead of falling back to -j1.
mutate-diff:
	+$(Q)scripts/mutate-diff.sh $(MUTATE_ARGS)
