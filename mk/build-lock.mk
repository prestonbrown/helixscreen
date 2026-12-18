# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build lock (scripts/build-lock.sh)
#
# Exclusive flock(1) locks on files beside the tree, .build-lock.<path, / as _>
# (gitignored), so a container that mounts the tree locks the same files:
#
#   - one per object directory, held by the Phase 2 make that a Phase 1
#     re-exec starts (`all` in mk/rules.mk, $(TEST_BIN) in mk/tests.mk), and by
#     the re-execs of the goals that compile outside those (the XML tools, the
#     sanitizer app builds), and by clean and clean-tests, so two builds never
#     compile into one object directory at once and a clean never runs under
#     one. compile-prereqs and a single object named as the goal take none.
#     The sanitizer and coverage builds have object directories of their own
#     and run beside the native one. A dual link (pi-both, pi32-both,
#     x86-both) also takes the fbdev build's object directory lock, since it
#     writes that build's binary, its symbols and its strip.
#   - one per binary, held by its link (atomic-link), so two links of one
#     binary take turns.
#
# A run never takes a lock: it runs a snapshot of the binary
# (scripts/bin-snapshot.sh), which a relink cannot change, so no compile or
# link ever waits on a run.
#
# Each lock is a descriptor that every process make starts under it inherits,
# so it lasts until the last of them exits, and a sub-make holding one through
# its parent passes straight through. A Phase 1 recipe that is the make's only
# job runs in its implicit job slot, so a make waiting there holds no jobserver
# token. With two locking goals at once (`make all t`, compile_commands' `make
# all test-build`) the second one's Phase 1 waits holding one token until the
# first's Phase 2 lets the lock go.

# $(call build_lock_file,<directory or binary>): its lock file.
build_lock_file = $(CURDIR)/.build-lock.$(subst /,_,$(patsubst $(CURDIR)/%,%,$(abspath $(1))))

# A dry run (-n, -q) runs a line naming $(MAKE), so it never takes a lock.
build_lock_dry = $(findstring n,$(firstword -$(MAKEFLAGS)))$(findstring q,$(firstword -$(MAKEFLAGS)))

# $(call build_lock_exec,<object directory>,<what>): the prefix of a command
# that runs under the directory's lock.
build_lock_exec = $(if $(build_lock_dry),,scripts/build-lock.sh exec $(call build_lock_file,$(1)) '$(2)' --)

# The prefix of a Phase 1 re-exec: Phase 2 runs under the object directory's
# lock. A dual link (mk/pi-dual-link.mk) writes into $(FBDEV_BUILD_DIR) too, so
# it then takes the lock a single fbdev build of that directory holds, always
# after its own: two makes take the pair in one order, and a single build only
# ever takes one.
BUILD_LOCK_EXEC = $(call build_lock_exec,$(OBJ_DIR),make $(or $(MAKECMDGOALS),all))$(if \
    $(PI_DUAL_LINK), $(call build_lock_exec,$(FBDEV_BUILD_DIR)/obj,make $(or $(MAKECMDGOALS),all) for fbdev))

# In a link recipe (atomic-link, mk/rules.mk): the binary's lock.
build_lock_link = . scripts/build-lock.sh && build_lock_hold $(call build_lock_file,$@) 'link $@' || exit 1;

# $(call run_snapshot,<binary>): at the start of a recipe line that runs
# <binary>, set $$helix_run_bin to a snapshot of it for the rest of that line's shell
# (exported, for the shells the shard runner starts), and drop it at the end.
# A second call on the same line keeps the first snapshot; one inherited from
# another shell (helix_run_owner names the shell that took it) is never reused,
# so this line's EXIT never drops the caller's.
run_snapshot = [ "$${helix_run_owner:-}" = $$$$ ] || unset helix_run_bin; export helix_run_owner=$$$$; \
	: "$${helix_run_bin:=$$(scripts/bin-snapshot.sh take $(1) $$$$)}"; export helix_run_bin; \
	trap 'scripts/bin-snapshot.sh drop "$$helix_run_bin"' EXIT;
