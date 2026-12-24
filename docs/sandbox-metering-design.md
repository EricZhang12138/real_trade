# A strategy cannot under-report its work

Dec 24, 2026 · **Built.** Measured on the Mac (Python 3.14) and on the Jetson (Python 3.10). Extends the metering in
[l1-modeled-latency-design.md](l1-modeled-latency-design.md) (D-C5).

## Problem

In the metered league (`l1m`) the work your code does is your delay: less work, earlier orders. The meter runs in the
same Python process as the strategy it measures. An independent review found one way to report less work than was
done. Looking further, I found many, and some need no tricks at all: return an answer whose `.get` method does the
thinking, after the meter has stopped. Of fourteen attempts, ten got orders out without paying for them on Python
3.14, and twelve on Python 3.10.

## Design

Two walls. The first reads the code and refuses what reaches into the interpreter. The second makes sure that
whatever the first lets through is always measured.

| id | decision | why |
|---|---|---|
| **D-S1** | **Uploads are checked before they run.** The source is read, never executed. Allowed: a short list of imports (`math`, `itertools`, `heapq`, `bisect`, and named things from `collections`, `functools`, `statistics`, `dataclasses`, `enum`, `typing`). Refused: any other import, attributes that start with two underscores (except `__init__` and `__name__`), and `eval`, `exec`, `getattr`, `open` and their relatives. | A strategy that can reach `sys`, the host's own module or a second thread can change the meter itself. Nothing inside one Python process stops that for good, so such code must not get in. |
| **D-S2** | **The kit has the same check.** `tp-run` warns when the arena would refuse a file. | No surprise at upload. |
| **D-S3** | **The protocol runs on private copies of the two pipes.** The strategy's own output goes nowhere. | `print()` could write a ready-made reply with any cost in it. |
| **D-S4** | **Strategy code runs in exactly one place:** a single host function that makes the call, copies the answer out, and lets go of everything the strategy made, before it returns. With metering on, that whole function is what is measured. | Looking up a method, reading an answer, and throwing an object away can each run strategy code. All three used to happen after the meter had stopped. |
| **D-S5** | **The answer leaves as a byte copy** (`marshal`), which takes only plain built-in data. | An answer that is really an object is refused instead of being read. One built-in call, so it adds about 0.4 µs to every callback's cost. |
| **D-S6** | **Automatic garbage collection is off.** The host function collects every 64 callbacks, on the strategy's bill. | Otherwise leftover objects are cleaned up at a moment of the collector's choosing, and cleaning up can run strategy code. |
| **D-S7** | **A callback that raises is billed** for the work it did first. The error text is built without running any strategy code. | Raising must not be a way to think for free. (Added with the hidden-price change; it belongs with the rest.) |
| **D-S8** | **Only code the arena accepts today competes.** A round skips stored strategies that fail the check. | Rules can be added after a strategy was uploaded. |
| **D-S9** | **The metered league needs Python 3.12 or newer.** On an older Python it does not exist: no board, and asking for a round is refused. | Before 3.12 the meter is built on a tracing hook that Python switches off while it cleans up a dropped object. `x = Thing(); x = None` with a `__del__` is enough to think for free there, and nothing inside the process can change it. Found on the Jetson (3.10): 5 orders for 7,250 ns instead of 7,008,000. |

Also here, from the same review:

- **`Side` and `OrderType` are whole-number enums in both the kit and the sandbox.** They were an enum in one and
  plain numbers in the other, so `fill.side.value` worked locally and failed in the arena.
- **A match remembers that a strategy raised.** The match page shows how many callbacks raised and what the first
  one said. Before, the step was skipped and nothing recorded why.

## Result

Each strategy does one piece of heavy work (about 1.4 ms on the meter) per order, somewhere it hopes is not measured.
The rule: no order goes out before its work has been billed. 6 callbacks each (70 for the two garbage ones). Python
3.14.

| What it tries | Before | Upload check now | At run time now |
|---|---|---|---|
| Swap `sys.stdout`, rewrite the cost in each reply | 6 orders for 6 ns | refused | billed in full |
| `print` a ready-made reply | orders for 1 ns each | accepted | nothing happens |
| Return an object whose `.get` does the work | 6 orders for 1,020 ns | accepted | never runs |
| Patch `json.dumps` | 6 orders for 6 ns | refused | billed in full |
| Patch `json.loads` | 7 orders for 7,940 ns | refused | never runs |
| Do the work when the host looks up the method | 6 orders for 7,620 ns | accepted | never runs |
| Do the work when the observation is thrown away | 5 orders for 7,420 ns | accepted | billed in full |
| Raise an error that does the work when thrown away | 3 orders for 5,460 ns | accepted | billed in full |
| Put an object in a variable, then drop it | billed in full | accepted | billed in full |
| Drop a generator whose `finally` does the work | billed in full | accepted | billed in full |
| Leave garbage for the collector | nothing happened | accepted | billed when collected |
| Switch garbage collection back on | nothing happened | refused | forfeits the match |
| Replace the meter's price calculation | 6 orders for 6 ns | refused | **still works** |
| Do the work on a second thread | 137 orders for 88,540 ns | refused | **still works** |

- **An honest strategy** is billed 1,401,920 ns per order here (1,401,500 before): the 0.4 µs of D-S5.
- **On Python 3.10 four of these rows are not billed** (the two "thrown away" rows and the two "drop" rows), with
  the old host and the new one alike. That is D-S9: no metered league there.
- **The last two rows are why the upload check exists.** Code that reaches the host itself cannot be stopped from
  inside the same process. The check refuses it.
- **From everything a strategy may import or is handed, nothing dangerous is within four attribute steps** (a
  module, a frame, code, `eval`). A test checks this on whichever Python runs it.

## What changes for players

- Imports outside the list are refused. So are double-underscore attributes and the reflective built-ins.
- `print()` in the arena goes nowhere. It still prints locally.
- Metered costs go up by about 0.4 µs per callback, for everyone.
- The kit's own meter (`run_l1_match(..., metered=True)`) still works on older Pythons, as an estimate.

## Not included

- **The upload check reads text. It is a filter, not a proof.** gVisor stays the outer wall.
- **Run directly, without the check, the last two rows still work.** Tests that drive the sandbox by hand rely on
  that to exercise the older tripwires.
- **Checking a sample of matches by running them again** does not catch any of this: a strategy that cheats the same
  way twice gets the same result twice.
