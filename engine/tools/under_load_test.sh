#!/usr/bin/env bash
# Checks under_load.sh. About 25 seconds, with three short loops at most.
# It touches only the processes it starts itself.
#
#   engine/tools/under_load_test.sh [path/to/under_load.sh]

S=${1:-"$(cd "$(dirname "$0")" && pwd)/under_load.sh"}
fails=0
check() {   # name, got, want
    if [ "$2" = "$3" ]; then echo "  ok    $1"
    else echo "  FAIL  $1: got $2, want $3"; fails=$((fails + 1)); fi
}
alive() { n=0; for p in "$@"; do kill -0 "$p" 2>/dev/null && n=$((n + 1)); done; echo "$n"; }
# The processes a script has started, once there are as many as expected (or after 10 s).
children() {   # parent, how many
    local tries=0 found=""
    while [ "$tries" -lt 100 ]; do
        found=$(pgrep -P "$1" | tr '\n' ' ')
        [ "$(echo $found | wc -w | tr -d ' ')" -ge "$2" ] && break
        sleep 0.1; tries=$((tries + 1))
    done
    echo $found
}

bash "$S" --loops 2 --seconds 20 -- sh -c 'exit 7' 2>/dev/null; check "the command's status is passed on" $? 7
bash "$S" --loops 0 -- sh -c 'exit 5' 2>/dev/null;              check "no loops at all" $? 5
bash "$S" --loops 2 --seconds 1 -- sleep 3 2>/dev/null;         check "the loops end before the command does: status 3" $? 3
bash "$S" --loops x -- true 2>/dev/null;                        check "a mistake in the arguments: status 2" $? 2
bash "$S" --loops 2 2>/dev/null;                                check "no command: status 2" $? 2

# The script is killed outright, as when a command is cut off before its last
# line. This is the case that once left 120 loops running for nine hours: the
# loops must end by themselves.
bash "$S" --loops 3 --seconds 6 -- sleep 40 2>/dev/null &
main=$!
kids=( $(children "$main" 4) )
check "killed outright: it had started three loops and the command" "${#kids[@]}" 4
kill -9 "$main"; wait "$main" 2>/dev/null
sleep 1;  check "killed outright: all four are still there a second later" "$(alive "${kids[@]}")" 4
sleep 8;  check "killed outright: after their 6 seconds the loops are gone, the command is not" "$(alive "${kids[@]}")" 1
kill "${kids[@]}" 2>/dev/null   # the command, and any loop a broken script left behind
sleep 0.5; check "killed outright: nothing of it is left" "$(alive "${kids[@]}")" 0

# Asked to stop: the loops and the command go at once.
bash "$S" --loops 3 --seconds 60 -- sleep 40 2>/dev/null &
main=$!
kids=( $(children "$main" 4) )
asked=$SECONDS
kill -TERM "$main"; wait "$main" 2>/dev/null
check "asked to stop: status 143" $? 143
[ $((SECONDS - asked)) -le 5 ]
check "asked to stop: it stopped at once, not when the command was done" $? 0
sleep 1;  check "asked to stop: nothing is left a second later" "$(alive "${kids[@]}")" 0
kill "${kids[@]}" 2>/dev/null

if [ "$fails" -eq 0 ]; then echo "under_load.sh: all checks passed"; else echo "under_load.sh: $fails failed"; fi
exit "$fails"
