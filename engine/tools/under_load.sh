#!/usr/bin/env bash
# Run a command while busy loops fight it for the processor, the way a starved
# test machine would (docs/realtime-tests-design.md, "Starving a machine on
# purpose").
#
#   engine/tools/under_load.sh [--loops N] [--seconds S] [--core C] -- command [args...]
#
#   --loops N     how many loops (default 40; 0 runs the command with none)
#   --seconds S   every loop ends by itself after S seconds (default 300)
#   --core C      Linux only: squeeze the loops and the command onto core C
#
# Every loop carries its own time limit, so it ends even when this script is
# cut off before it can stop them. Do not start such loops by hand. On Dec 26,
# 2026, 120 of them outlived the commands that were meant to stop them and kept
# a ten-core Mac at 100% for nine hours: a command that is cut off never
# reaches its last line, so "kill them at the end" is not enough.
#
# The command runs with no input (its standard input is /dev/null).
#
# Exit status: the command's own. 3 if the loops ended before the command did:
# the load was then not there for the whole run, so give a longer --seconds.
# 2 for a mistake in the arguments.

loops=40
seconds=300
core=""

fail() { echo "under_load.sh: $1" >&2; exit 2; }
is_count() { case "$1" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }

while [ $# -gt 0 ]; do
    case "$1" in
        --loops)   [ $# -ge 2 ] || fail "--loops needs a number";   loops=$2;   shift 2 ;;
        --seconds) [ $# -ge 2 ] || fail "--seconds needs a number"; seconds=$2; shift 2 ;;
        --core)    [ $# -ge 2 ] || fail "--core needs a number";    core=$2;    shift 2 ;;
        --)        shift; break ;;
        -h|--help) sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *)         fail "unknown option '$1' (the command goes after --)" ;;
    esac
done
is_count "$loops" || fail "--loops must be a whole number, not '$loops'"
is_count "$seconds" && [ "$seconds" -gt 0 ] || fail "--seconds must be a whole number above 0, not '$seconds'"
[ $# -gt 0 ] || fail "no command given (it goes after --)"

# One core for everything: start again under taskset, and the loops and the
# command inherit it.
if [ -n "$core" ]; then
    is_count "$core" || fail "--core must be a whole number, not '$core'"
    command -v taskset >/dev/null 2>&1 || fail "--core needs taskset, which this machine does not have (Linux only)"
    exec taskset -c "$core" bash "$0" --loops "$loops" --seconds "$seconds" -- "$@"
fi

pids=()
cmd=""
stop() {
    [ -n "$cmd" ] && kill "$cmd" 2>/dev/null
    [ ${#pids[@]} -gt 0 ] && kill "${pids[@]}" 2>/dev/null
    wait 2>/dev/null
}
trap stop EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

i=0
while [ "$i" -lt "$loops" ]; do
    # SECONDS counts the seconds this shell has run. The loop looks at nothing
    # else, so it is busy the whole time and still ends by itself.
    ( trap - EXIT INT TERM HUP
      end=$((SECONDS + seconds))
      while [ "$SECONDS" -lt "$end" ]; do :; done ) &
    pids+=($!)
    i=$((i + 1))
done
echo "under_load.sh: $loops loops, each for at most $seconds s" >&2

started=$SECONDS
"$@" < /dev/null &
cmd=$!
wait "$cmd"
rc=$?
cmd=""

# Were the loops still there when the command finished? They were started just
# before it, so they were gone once it had run for their whole time limit.
if [ "$loops" -gt 0 ] && [ $((SECONDS - started)) -ge "$seconds" ]; then
    echo "under_load.sh: the loops ended before the command did (it returned $rc)." >&2
    echo "under_load.sh: the load was not there for the whole run. Give a longer --seconds." >&2
    rc=3
fi
exit "$rc"
