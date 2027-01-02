# Real-time tests on a machine that cannot keep up

Dec 25, 2026 · **Built.** Measured on the Mac and on the Jetson.

## Problem

A live L2 match runs on a clock. It starts, ticks and ends whether or not the test's bots got any time on a CPU.
Some tests also carry a line that says "enough happened": something traded, more than 100 messages got through. On
a crowded machine that line fails although nothing is wrong.

On Dec 25 three runs on GitHub failed this way, each on a different line: the cut-off test under the thread
checker, then twice the macOS runner. The first two were fixed one at a time
([gateway](l2b-gateway-design.md), [house bots](l2-house-bots-design.md), both under Limits). This is the pass
over the rest.

## Design

| id | decision | why |
|---|---|---|
| **D-T1** | **What does not depend on speed is always checked:** the recording replays, nothing is skipped or out of order, a bad message is refused. | It holds on any machine. |
| **D-T2** | **A line that needs the bots to have acted in time is judged only when they kept pace.** Each bot notes, for every tick it handles, whether the next tick was already due. Kept pace: at most one tick in ten handled late. | The same rule the house bots use for themselves (house bots D-H9). |
| **D-T3** | **False and the bots did not keep pace: the test prints `[too busy] ... not judged` and goes on.** False and they did keep pace: it fails as before. | A slow machine is told apart from a bug, and it shows in the log. |
| **D-T4** | **Only lines seen to fail get the rule.** | The rule makes a test weaker on a slow machine. No reason to pay that where nothing fails. |
| **D-T5** | **"Nobody waited for a timeout" is timed per match** (under 5 s; a bot's timeout is 10 s), not over fifteen matches in a row. | Fifteen matches take as long as the machine makes them take. |
| **D-T6** | **The checks print the tests' output every time** (`ctest --verbose`). | Otherwise a "not judged" line is only seen when something else fails. |

The helper is `engine/tests/pace.hpp`: `Pace` (one per bot), `kept_pace`, `CHECK_PACED`.

## Result

Nine live tests were starved on the Jetson: the test and a number of busy loops share one core, which is how the
old tests can be made to fail the way they did on GitHub. Five have a line that fails. Ten runs each.

| test | the line | normal build, 40 busy loops: old | new | thread checker, 12 busy loops: old | new |
|---|---|---|---|---|---|
| l2a: live shm match replays | something traded | 6 failed | 0 (6 not judged) | 1 failed | 0 |
| l2a: one stream, nothing skipped | over 100 messages | 6 failed | 0 (6 not judged) | 3 failed | 0 (3 not judged) |
| l2a: a full stream makes the watcher wait | any message | 0 | 0 | 0 | 0 |
| l2b: every player is told the match is over | the time it took | 0 | 0 | 10 failed | 0 |
| l2b: the tape is in time order | over 100 messages | 3 failed | 0 (5 not judged) | 3 failed | 0 (5 not judged) |

- **"Any message" was seen false once,** in an earlier run of the new test (thread checker, 12 busy loops). The old
  test would have failed there.
- **The lines are still alive.** With the match made to ignore every order, each of the four "enough happened"
  lines fails on a machine that keeps pace (the Mac, 2 of 2 each). With the end-of-match message sent 6 s late,
  the time line fails. That last check found a mistake in the first version of D-T5, which timed only the part
  after the match and let it through.
- **Four tests never failed, so they are unchanged** (D-T4): the invalid order is answered, the localhost match,
  floods are refused, a player dropping mid-match. No failure in 20 runs each squeezed onto one core, nor in 6
  more under the thread checker with 18 busy loops on all six cores.
- **All 90 engine tests pass** on the Mac (normal build, thread checker, address checker) and on the Jetson
  (normal build, thread checker twice).

## Starving a machine on purpose

The results above come from running a test while busy loops fight it for the processor. Use
`engine/tools/under_load.sh` for that, and never loops started by hand:

```
engine/tools/under_load.sh --loops 40 --seconds 300 -- ./engine/build/tp_tests
engine/tools/under_load.sh --loops 12 --seconds 300 --core 2 -- ./engine/build-tsan/tp_tests    # the Jetson
```

| What it does | Why |
|---|---|
| Every loop ends by itself after `--seconds` | It still ends when the script is cut off before it can stop the loops. |
| `--core` puts the loops and the test on one core (Linux) | That is what makes the old tests fail on the Jetson. Loops spread over all six cores did not. |
| Exit status 3 when the loops ended before the test did | The load was then not there for the whole run, and the result says nothing. |

- **Why a script.** On Dec 26, 2026 a session started 40 loops by hand, three times, each with a `kill` as the last
  line of the same command. The commands were cut off before that line. The 120 loops kept a ten-core Mac at 100%
  for nine hours, and everything timed on it in those hours was timed on a starved machine.
- **Measured** on the Mac (bash 3.2) and the Jetson (bash 5.1), with three loops and a limit of 6 seconds: killed
  outright, the loops were gone after their 6 seconds; asked to stop, the loops and the command were gone within a
  second. With `--core 5` on the Jetson the command and the loops ran on core 5.
- **The script has its own check,** `engine/tools/under_load_test.sh` (12 checks, about 25 seconds), which also
  runs in the engine's job on GitHub. Broken on purpose in five ways, the script failed a check each time.
- **GitHub's machines cannot be hit this way.** Every job in `.github/workflows/ci.yml` has a time limit (15, 20
  and 30 minutes), and its machine is thrown away when the job ends.

## Limits

- **On a machine that slow, those lines are not checked in that run.** The log says which.
- **"Kept pace" is measured by the test's own bots.** A fault that only shows on a slow machine, and looks like
  slowness, would be excused there. It still fails on a machine that keeps pace.
- **The four unchanged tests may yet fail on a runner worse than what was tried here.** The helper is there for
  that day.
- **Not covered here:** the two open points of the house-bot tests ([house bots](l2-house-bots-design.md), Limits).
- **GitHub's macOS job stayed "allowed to fail", and on Jan 2, 2027 the owner had it taken out of CI.** It often
  never started, and the run on `main` was then marked as failed. Since the same day CI runs on GitHub's Linux ARM
  machine. For the fence and for timing on pinned cores, the ARM machine that counts is still the Jetson.
