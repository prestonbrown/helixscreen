# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build lock (scripts/build-lock.sh)
#
# flock(1) locks on files beside the tree, .build-lock.<path, / as _>
# (gitignored), so a container that mounts the tree locks the same files:
#
#   - one per object directory, held EXCLUSIVE by the Phase 2 make that the
#     Phase 1 re-execs (`all` in mk/rules.mk, $(TEST_BIN) in mk/tests.mk) start,
#     so two builds never compile into one object directory at once. The
#     sanitizer and coverage builds have object directories of their own and
#     run beside the native one.
#   - one per binary, held EXCLUSIVE by its link (atomic-link) and SHARED by
#     every recipe that runs it (shards, tag runs, the tests/ui slices), so a
#     relink waits for the runs that started on the old binary and a run waits
#     for a link in progress. A build with nothing to link never waits on a run.
#
# Each lock is a descriptor that every process started under it inherits, so
# it lasts until the last of them exits, and a sub-make holding one through
# its parent passes straight through. The Phase 1 recipe runs alone in make's
# implicit job slot, so a make waiting there holds no jobserver token; a link
# waiting on running shards holds the slot its recipe runs in.

# $(call build_lock_file,<directory or binary>): its lock file.
build_lock_file = $(CURDIR)/.build-lock.$(subst /,_,$(patsubst $(CURDIR)/%,%,$(abspath $(1))))

# The prefix of a Phase 1 re-exec: Phase 2 runs under the object directory's
# lock. A dry run (-n, -q) still runs that line, as it names $(MAKE), and never
# waits on a build.
BUILD_LOCK_EXEC = $(if $(findstring n,$(firstword -$(MAKEFLAGS)))$(findstring q,$(firstword -$(MAKEFLAGS))),,\
    scripts/build-lock.sh exec exclusive $(call build_lock_file,$(OBJ_DIR)) 'make $(or $(MAKECMDGOALS),all)' --)

# $(call build_lock_shared,<binary>): at the start of a recipe line that runs
# <binary>, the shared lock for the rest of that line's shell.
build_lock_shared = . scripts/build-lock.sh && build_lock_hold shared $(call build_lock_file,$(1)) 'make $(or $(MAKECMDGOALS),$@)' || exit 1;

# In a link recipe (atomic-link, mk/rules.mk): the binary's exclusive lock.
build_lock_link = . scripts/build-lock.sh && build_lock_hold exclusive $(call build_lock_file,$@) 'link $(notdir $@)' || exit 1;
