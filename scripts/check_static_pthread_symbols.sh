#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Fails when a statically linked glibc binary lacks a pthread function libstdc++
# reaches through a weak reference. ld does not extract an archive member to
# satisfy a weak undefined symbol, and it rewrites a call to one that stays
# unresolved into nop.w, silently: std::shared_mutex's try_lock then "succeeds"
# without locking and its unlock leaves phantom readers that hang the next
# writer (#2252), std::thread::join() throws instead of joining, and
# ~condition_variable skips pthread_cond_destroy's wait for woken waiters.
# mk/cross.mk names each one with -Wl,-u on every static glibc target, and its
# `symbols` step runs this over the nm map it writes.
#
# usage: scripts/check_static_pthread_symbols.sh <nm map>
#   <nm map>  `nm -nC` output for the unstripped binary (build/<target>/bin/helix-screen.sym)
# Exit 0 when every function below is defined, 1 naming each one that is not,
# 2 on a missing or empty map.

set -u

# The weak targets the app's own std:: primitives call. Others libstdc++ names
# weakly (the timed and clock locks, pthread_cancel) have no user in src/, and
# --gc-sections drops them from a correct link too, so their absence proves nothing.
REQUIRED="pthread_rwlock_tryrdlock pthread_rwlock_trywrlock pthread_cond_destroy pthread_join pthread_detach"

map=${1:-}
if [ -z "$map" ] || [ ! -s "$map" ]; then
    echo "check_static_pthread_symbols: no nm map at '${map}'" >&2
    exit 2
fi

missing=""
for fn in $REQUIRED; do
    # A defined function: text (T/t) or a weak definition (W/w is only weak when
    # defined in nm's map of a linked executable; an undefined one never appears).
    if ! awk -v fn="$fn" '$NF == fn && $(NF-1) ~ /^[TtWw]$/ { found = 1 } END { exit !found }' "$map"; then
        missing="$missing $fn"
    fi
done

if [ -n "$missing" ]; then
    echo "check_static_pthread_symbols: $map lacks:$missing" >&2
    echo "ld rewrote every call to these into nop.w; name each with -Wl,-u,<function> in the target's TARGET_LDFLAGS (mk/cross.mk)" >&2
    exit 1
fi
echo "check_static_pthread_symbols: $map defines $REQUIRED"
