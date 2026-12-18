# SPDX-License-Identifier: GPL-3.0-or-later
# shellcheck shell=sh
#
# stop_procs <grace>: stop every process the pids() of the caller prints (one pid per
# line, re-read each second), the one way a job or the lanes of a gate are stopped.
# Each gets TERM once, so a make deletes the target it was writing; what is left
# after <grace> seconds gets KILL. Returns once none is left, with the count it
# signalled in stop_procs_stopped, or returns 1 after <grace> + 10 seconds,
# naming the survivors on stderr. POSIX sh, and no single quote anywhere:
# scripts/test-host-run.sh ships this text inside a single-quoted sh -c.
#
# A make gets its TERM only while none of the processes is its child. Once TERMed,
# make kills its children itself and then waits for them, returning a
# jobserver token for each one it reaps; and make 4.3 resets SIGTERM to its default
# at the top of that handler and unblocks the fatal signals after every reap,
# so a second TERM reaching it meanwhile kills it at once, with the tokens of
# the children not reaped yet. A second TERM always can: a parent make forwards
# its own to a sub-make in the same pass as a TERM to it. A make that gets no
# TERM leaves through die(2) once its children have died, which returns every
# token; a make with no children holds none, so its TERM is safe. A make whose
# only children pids() does not list reads as childless, gets its TERM, and
# forwards the TERM to them itself. A make run with -k would start new jobs
# after its children died, so it would last until the KILL.

# comm and ppid of $1: /proc/<pid>/stat reads "pid (comm) state ppid ...".
stop_procs_stat() {
    stop_procs_s=$(cat "/proc/$1/stat" 2>/dev/null) || return 1
    comm=${stop_procs_s#*(}
    comm=${comm%%)*}
    stop_procs_s=${stop_procs_s##*) }
    # shellcheck disable=SC2086  # the stat fields, split on purpose
    set -- $stop_procs_s
    ppid=$2
}

# $1 gets its TERM this round unless it is a make with a child still to be killed.
stop_procs_term_ok() {
    stop_procs_stat "$1" || return 1
    case "$comm" in make | gmake) ;; *) return 0 ;; esac
    case "$stop_procs_parents" in *" $1 "*) return 1 ;; esac
    return 0
}

stop_procs() {
    stop_procs_grace=$1
    stop_procs_sent=" "
    stop_procs_t=0
    stop_procs_stopped=0
    while stop_procs_p=$(pids) && [ -n "$stop_procs_p" ]; do
        stop_procs_parents=" "
        for i in $stop_procs_p; do stop_procs_stat "$i" && stop_procs_parents="$stop_procs_parents$ppid "; done
        for i in $stop_procs_p; do
            if [ "$stop_procs_t" -ge "$stop_procs_grace" ]; then
                kill -KILL "$i" 2>/dev/null
            else
                case "$stop_procs_sent" in
                    *" $i "*) ;;
                    *)
                        stop_procs_term_ok "$i" || continue
                        kill -TERM "$i" 2>/dev/null
                        stop_procs_sent="$stop_procs_sent$i "
                        stop_procs_stopped=$((stop_procs_stopped + 1))
                        ;;
                esac
            fi
        done
        if [ "$stop_procs_t" -ge $((stop_procs_grace + 10)) ]; then
            # shellcheck disable=SC2086  # one pid per word
            echo "✗ still running after ${stop_procs_t}s:" $stop_procs_p >&2
            return 1
        fi
        sleep 1
        stop_procs_t=$((stop_procs_t + 1))
    done
    return 0
}
