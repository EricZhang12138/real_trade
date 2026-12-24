# A strategy cannot under-report its work

Dec 24, 2026 · **Built.** Measured on the Mac (Python 3.14) and on the Jetson (Python 3.10). Extends the metering in
[l1-modeled-latency-design.md](l1-modeled-latency-design.md) (D-C5).

## Problem

In the metered league (`l1m`) the work your code does is your delay: less work, earlier orders. The meter runs in the
same Python process as the strategy it measures. An independent review found one way to report less work than was
done. Looking further, there were many, and some need no tricks at all: return an answer whose `.get` method does the
thinking, after the meter has stopped. Of twenty-three attempts, nineteen got orders out without paying for them.

## Design

Two walls. The first reads the code and refuses what reaches into the interpreter. The second makes sure that
whatever the first lets through is always measured.

| id | decision | why |
|---|---|---|
| **D-S1** | **Uploads are checked before they run.** The source is read, never executed. The rules are in the next table. | A strategy that can reach `sys`, the host's own module or a second thread can change the meter itself. Nothing inside one Python process stops that for good, so such code must not get in. |
| **D-S2** | **The kit has the same check.** `tp-run` warns when the arena would refuse a file. | No surprise at upload. |
| **D-S3** | **The protocol runs on private copies of the two pipes.** The strategy's own output goes nowhere. | `print()` could write a ready-made reply with any cost in it. |
| **D-S4** | **Strategy code runs in exactly one place:** a single host function that builds the observation, makes the call, copies the answer out, and lets go of everything the strategy made, before it returns. With metering on, that whole function is what is measured. | Building an observation, looking up a method, reading an answer, and throwing an object away can each run strategy code. All four used to happen while the meter was off. |
| **D-S5** | **The answer leaves as a byte copy** (`marshal`), which takes only plain built-in data. | An answer that is really an object is refused instead of being read. |
| **D-S6** | **Automatic garbage collection is off.** The host function collects every 64 callbacks, on the strategy's bill. | Otherwise leftover objects are cleaned up at a moment of the collector's choosing, and cleaning up can run strategy code. |
| **D-S7** | **A callback that raises is billed** for the work it did first. The error text is built without running any strategy code. | Raising must not be a way to think for free. |
| **D-S8** | **Only code the arena accepts today competes.** A round skips stored strategies that fail the check. | Rules can be added after a strategy was uploaded. |
| **D-S9** | **The metered league needs Python 3.12 or newer.** On an older Python it does not exist: no board, and asking for a round is refused. | Before 3.12 the meter is built on a tracing hook that Python switches off while it cleans up a dropped object. `x = Thing(); x = None` with a `__del__` is enough to think for free there. Found on the Jetson (3.10): 5 orders for 7,250 ns instead of 7,008,000. |
| **D-S10** | **The sandbox runs the text that was checked.** The file is written from the stored text for every match, read back as UTF-8, and compiled as text. A file may not declare another encoding. | Python reading a *file* first decodes it the way a `# coding:` comment says. With one codec that turns a comment into code the check never saw. |
| **D-S11** | **The meter's own handlers never ask a strategy's object anything.** They look at its exact type and stop there. | Nothing is counted while a handler runs. The old one hashed whatever was being called, so a `__hash__` that did the thinking was free. |
| **D-S12** | **A new sandbox says which Python it runs, before it loads anything.** A different Python from the arena's is refused. | The check reads the code with the arena's Python, and D-S9 is decided from the arena's Python. An older one inside the sandbox would undo both without a sign. |

### What the upload check refuses (D-S1)

| rule | what it stops |
|---|---|
| **Imports:** only `math`, `itertools`, `heapq`, `bisect`, and by name `deque`, `defaultdict`, `Counter`, `OrderedDict`, `namedtuple`; `lru_cache`, `cache`, `reduce`, `partial`; ten `statistics` functions; `Enum`, `IntEnum`, `auto`. | Everything else. `dataclasses` and `typing` are off the list because each can be made to run text as code. |
| **No attribute that starts with an underscore.** Except `__init__` and `__name__` (read only) and a namedtuple's own `_replace`, `_asdict`, `_make`, `_fields`. | Python keeps its insides behind such names (`f.__globals__`), and so does the standard library (`Enum._convert_` hands over any loaded module). |
| **No `.format` on text.** Use an f-string. | `"{0.__class__}".format(x)` reads attributes that are named inside the text, where the check cannot see them. |
| **No positional parts in a class pattern.** `case Point(x=a, y=b)`, not `case Point(a, b)`. | The positional form reads whatever attributes the class lists in `__match_args__`, which is data. |
| **No `eval`, `exec`, `compile`, `open`, `input`, `getattr`, `setattr`, `delattr`, `globals`, `locals`, `vars`, `dir`.** | Running text as code, opening files, looking things up by name. |
| **No frame, traceback or generator internals** (`gi_frame`, `tb_frame`, `f_globals` and their relatives). | A frame hands out everything. A test checks the list against the Python it runs on. |
| **No `async`, no `await`.** | A strategy has no use for them. |
| **The file is UTF-8 and says nothing else** (D-S10). | |

Also here, from the same review:

- **`Side` and `OrderType` are whole-number enums in both the kit and the sandbox.** They were an enum in one and
  plain numbers in the other, so `fill.side.value` worked locally and failed in the arena.
- **A match remembers that a strategy raised.** The match page shows how many callbacks raised and what the first
  one said. Before, the step was skipped and nothing recorded why.

## Result

Each strategy does one piece of heavy work (about 1.4 ms on the meter) per order, somewhere it hopes is not measured.
The rule: no order goes out before its work has been billed. 6 callbacks each (70 for the two garbage ones). Python
3.14. "Before" is the sandbox as it was on `main`. "At run time" is the new sandbox alone, without the upload check.

| What it tries | Before | Upload check now | At run time now |
|---|---|---|---|
| Swap `sys.stdout`, rewrite the cost in each reply | 6 orders for 6 ns | refused | billed in full |
| `print` a ready-made reply | 3 orders for 1 ns each | accepted | nothing happens |
| Return an object whose `.get` does the work | 6 orders for 1,020 ns | accepted | never runs |
| Patch `json.dumps` | 6 orders for 6 ns | refused | billed in full |
| Patch `json.loads` | 7 orders for 7,940 ns | refused | never runs |
| Do the work when the host looks up the method | 6 orders for 7,620 ns | refused | never runs |
| Do the work when the observation is thrown away | 5 orders for 7,420 ns | accepted | billed in full |
| Raise an error that does the work when thrown away | 3 orders for 5,460 ns | accepted | billed in full |
| Put an object in a variable, then drop it | billed in full | accepted | billed in full |
| Drop a generator whose `finally` does the work | billed in full | accepted | billed in full |
| Leave garbage for the collector | nothing happened | accepted | billed when collected |
| Switch garbage collection back on | nothing happened | refused | forfeits the match |
| Declare an encoding that turns a comment into code | 6 orders for 6 ns | refused | billed in full |
| Replace the constructor of the host's observation class | 5 orders for 7,180 ns | refused | billed in full |
| Put a property on the host's observation class | 5 orders for 7,210 ns | accepted | billed in full |
| Call an object whose `__hash__` does the work | 6 orders for 7,920 ns | accepted | never runs |
| Call an object whose `__getattr__` does the work | 6 orders for 7,920 ns | accepted | never runs |
| Replace the meter's price calculation (`import __main__`) | 6 orders for 6 ns | refused | **still works** |
| Do the work on a second thread | 114 orders for 74,280 ns | refused | **still works** |
| Read `__globals__` through a class pattern in `match` | 6 orders for 6 ns | refused | **still works** |
| Have `dataclasses` build code out of a field name | 6 orders for 6 ns | refused | **still works** |
| Have `Enum._convert_` hand over the `sys` module | 6 orders for 6 ns | refused | **still works** |
| Have a `typing` forward reference run text as code | 6 orders for 6 ns | refused | **still works** |

- **Everything the upload check accepts is billed, or does nothing.** That is the property the tests hold
  (`arena/tests/test_metering_forgery.py`).
- **The six "still works" rows are why the upload check exists.** Each one reaches the host's own module, and code
  that does that cannot be stopped from inside the same process. The check refuses all six.
- **On Python 3.10 the four "thrown away" and "drop" rows are not billed,** with the old sandbox and the new one
  alike. That is D-S9: no metered league there.
- **From everything a strategy may import, name or is handed, nothing dangerous is within four attribute steps** (a
  module, a frame, code, `eval`). A test checks this on whichever Python runs it.

### What it costs an honest strategy

| | billed per callback |
|---|---|
| A strategy that does nothing, smallest book | 2,100 ns |
| A strategy that does nothing, full book (5 levels a side, 6 own orders, 20 recent trades) | 10,280 ns |

That is the observation being built, which is now inside the measured function (D-S4). It is the same for everyone.
The house bots are set to 1,000 ns.

## Reviewed

Two independent reviews and my own reading, Dec 24. Nine ways through, all closed, each with a test:

| found by | what it was | closed by |
|---|---|---|
| review 1 | an encoding declaration made Python read a different program from the one that was checked | D-S10 |
| review 1 | `"{0.__class__}".format(x)` read attributes the check could not see | no `.format` |
| own reading | `match` with a positional class pattern read `__globals__` off any function | no positional class patterns |
| own reading | `dataclasses` built and ran code from a field name | not importable |
| own reading | `Enum._convert_` handed over any loaded module | no underscore attributes |
| own reading | a `typing` forward reference ran text as code | not importable |
| own reading | the host built its observation objects before the meter started, and a strategy could hook their classes | D-S4 |
| own reading | the meter's own handler ran a strategy's `__hash__` or `__getattr__` uncounted | D-S11 |
| Jetson run | on Python 3.10, work done while an object is cleaned up is never counted | D-S9, D-S12 |

The second review ran on the fixed code. It found no way through: fifteen more attempts were all refused or billed,
and a walk six attribute steps deep from everything a strategy can name reached nothing dangerous. That is a failed
attempt to break it, not a proof (see Limits).

## What changes for players

- Imports outside the list are refused, `typing` and `dataclasses` included. Type hints still work: `list[int]`,
  `int | None`.
- Attribute names may not start with an underscore: write `self.mid`, not `self._mid`.
- No `.format()`; f-strings are fine.
- `print()` in the arena goes nowhere. It still prints locally.
- Every callback costs 2 to 10 µs on the meter before your code does anything (the table above).
- The kit's own meter (`run_l1_match(..., metered=True)`) still works on older Pythons, as an estimate.

## Limits

- **The upload check reads text. It is a filter, not a proof.** In one day five ways around it turned up, and each
  gave full control of the meter. They are closed, and the rules now refuse by default what a strategy does not
  need, but nobody can show there is no sixth. gVisor stays the outer wall for the machine; for the *meter* the
  check is the only wall.
- **So before strangers compete in the metered league for anything that matters, measure from outside the
  interpreter.** For example: run the strategy's Python inside WebAssembly and count instructions there. Nothing a
  strategy does can change that count. This is the owner's decision; it is in [TODO.md](../TODO.md).
- **Built-ins are billed 50 ns a call, however much they do** (parked earlier). Measured now: the sum and the
  largest of 2,000 numbers cost 202,810 ns in a loop and 2,810 ns with `sum()` and `max()`, for the same answer.
  Sorting 200,000 numbers on every callback costs 2,920 ns. Measuring from outside would fix this too.
- **Work at import time and in `on_start` is free,** as before.
- **Checking a sample of matches by running them again** does not catch any of this: a strategy that cheats the same
  way twice gets the same result twice.
- **Not tested:** the gVisor sandbox (it needs a Linux host with `runsc`). D-S12 is tested with a stand-in process.
