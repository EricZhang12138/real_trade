# Real time only: taking L0 and L1 out

Jan 1, 2027 · **Agreed by the owner on Jan 2** ("yes to all three decisions": D-R1, D-R2, D-R3). **Nothing is
removed yet.** Done so far, both on Jan 2: step 0 (`main` is tagged `four-tiers`) and step 1 (real time has
pinned fingerprints). Measured on the Mac and the Jetson (see Checked).

## Problem

The owner, Jan 1: "I want to remove L0 and L1 and only keep L2a and L2b."

The project has four ways to play on one matching engine ([the four tiers](four-tiers-explained.md)). The two
that are not real time are where Python strategies live, and much of what is unfinished about going public is
there because of them: a sandbox for players' Python, a meter that shares a process with the strategy it
measures, a hosting rule (gVisor) and a rule about which Python.

## What is there today

Lines of code in files that exist only for L0 and L1, counted on `main` at `eec6e12` (docs left out):

| part | lines | under this design |
|---|---|---|
| `kit/`: the Python strategy kit (its binding to the engine, the strategy API, a meter, the upload check, examples, tests) | 2,013 | deleted |
| website: the sandbox, its host and meter, the Python match runner, the Python upload check, the backtest (7 files) | 1,362 | deleted |
| website tests of those (14 files) | 1,779 | deleted |
| engine: the L1 driver, its event queue and `test_l1.cpp` | 857 | deleted |
| engine: the L0 driver, `run_match` and their two test files | 437 | kept as our own tool (D-R3) |
| **all of it** | **6,448 of 20,243** | **6,011 deleted** |

- By language: 4,792 of 7,087 lines of Python, and 1,656 of 12,713 lines of C++.
- A dozen files that serve both sides (3,484 lines) are cut down, not deleted: the scheduler, the web app, the
  demo data, three website tests, `agent.hpp`, `bots.hpp`, `log.cpp` and three engine test files. Smaller edits
  go into the settings, the data model, the page templates, the build file and CI.
- **The real-time modes do not need the other two.** They share the match core, the book, the market and the
  random numbers. Their house bots are their own code (`l2_house.hpp`) and take one helper from `bots.hpp`.
- **What only L0 and L1 have: the two golden hashes.** No real-time test is pinned. A replay is compared with
  the live run, or with a second replay, inside the same test run. (True on Jan 1. Step 1 changed it: D-R4.)

## Design

| id | decision | why |
|---|---|---|
| **D-R1** | **Players write C++, and the site has real-time leagues only.** L0, L1 and Python strategies go. | The owner's direction. A Python strategy cannot play real time as built. **Agreed Jan 2.** What it costs is the first point under Limits. |
| **D-R2** | **Delete, do not hide.** Before the first deletion `main` gets the tag `four-tiers`. | Hidden code still has to be kept building and passing. The tag brings all of it back with one command. **Agreed Jan 2;** the tag is on `b1f85d7`. |
| **D-R3** | **The round-based simulator stays in the engine as our own tool:** the L0 driver, its house bots, `run_match` and their tests. No league, no Python, nothing on the site. | It holds the only pinned fingerprint of matching, market and house bots together. A match of 2,000 steps takes 0.01 s; a real-time match takes 20 s and never comes out the same twice. Cutting a third of the code without it is cutting without a net. It can go later, in one step. **Agreed Jan 2.** |
| **D-R4** | **Real time gets pinned tests of its own, before anything is cut.** In `test_l2a.cpp`: the log of the hand-built recording, line by line, and the replay of a long made-up recording (20,000 events) with what is in it counted and pinned. In `test_fuzz.cpp`: the state of the core after the 20,000-message stream. Beside them, four small tests: what a maker earned (live and in the replay), the rank of equal profits, the lowest price, the two fee rates. | All of it is deterministic and needs neither L0 nor L1. Before step 1 the hash of a replay was only compared with the live run's or with a second replay's, so a change to the log or to the core moved both alike. After this change real time is the product. The long recording and the small tests are not in the design as first written: the hand-built recording has five events, and a review found more that no test noticed (see Checked). |
| **D-R5** | **L1 goes completely:** the driver, the event queue, wake-ups, the meter's hooks in `Agent`, its log records, its tests and its golden hash. | Nothing else uses them: only `l1_engine.*`, the kit's binding and two lines of `bots.hpp` (checked). |
| **D-R6** | **The website stops using the kit and the sandbox.** What is left: accounts, upload (which compiles on the L2a machine), compete, rounds, the two boards, match pages, logs. | `arena/l2a.py` (79 lines) already does the whole exchange with the L2a machine. The site becomes plain Python with nothing compiled in it. |
| **D-R7** | **The site has to know where the L2a machine is** (`TP_L2A_CMD`). In development it defaults to this machine; in production it must be set, or the site refuses to start. `TP_L2A_FENCE=off` is never a default: on a Mac it is typed by hand. The rule that production runs gVisor goes; the rule that it keeps the fence on stays. | Today L2a is an extra that is off unless switched on. It becomes the only league. The one unsafe switch stays something a person writes. |
| **D-R8** | **The database starts again,** and the columns only Python needed go from the model: `Strategy.kind`, `Match.runtime`, `Participant.cheat`, `Participant.errors`. | Nothing is deployed. The local data is 14 demo matches of 4 Python strategies from Dec 24; it is deleted only with the owner's yes. |
| **D-R9** | **A match page's profit chart is worked out once, when the match is stored,** and kept as a few hundred points. | Today the chart reads L0 records only, so a real-time match page has no chart (checked on a real-time log: no points). A 20-second log is 45 MB, about half a second to read each time the page is opened, and more for a longer match. |
| **D-R10** | **Logs are stored compressed, and the bundle of logs is built on disk and capped by size.** | A 5-second log is 9.7 MB, and 1.2 MB compressed. Today the bundle of the last 50 logs is compressed afresh, in memory, on every request: 2.25 GB to compress at 45 MB a log. |
| **D-R11** | **Tests: ratings, boards and pages are tested on made-up results. Only the tests that need a real match play one** (as `test_l2a_league.py` does: 1.5 seconds a match). CI no longer builds the kit; it keeps Python 3.10, which the Jetson runs `l2a_host.py` on, and one current version. | A real-time match is slow and cannot be repeated exactly. |
| **D-R12** | **A short guide, "your first C++ bot", replaces `kit/GUIDE.md`.** The README, `TODO.md`, the tier docs and the tiers diagram (both copies) are rewritten for two modes. The design docs about L0, L1, the kit and the sandbox stay as history, with a one-line banner. The PRD gets a dated note and no other edit. | A new player has only the example file (47 lines) and the upload page. The PRD is the owner's. |

Rejected:
- **Hiding L0 and L1 on the site and keeping the code.** See D-R2.
- **Keeping L0 as a league for Python players and dropping only L1.** It takes the meter away, which is the
  unsolved part, but keeps the kit, the sandbox and the gVisor rule alive for one mode.
- **Deleting the round-based simulator in the same change.** See D-R3.
- **A copy of the removed code in a folder or on a branch.** The tag does that.

## Order of work

One pull request a step, each on the one before, each leaving `main` passing. Each is asked about before it is
merged.

| step | what | afterwards |
|---|---|---|
| 0 | tag `main` as `four-tiers`. **Done Jan 2** (`b1f85d7`) | everything as it is today can be brought back: `git checkout four-tiers` |
| 1 | pin the real-time fingerprints (D-R4). **Done Jan 2** | a net under real time before anything is cut |
| 2 | the website plays real time only (D-R6 to D-R11) | the site no longer imports the kit |
| 3 | delete the Python side: `kit/`, the sandbox, the meter, their tests; CI without the kit | no code for Python strategies is left |
| 4 | the engine: L1 out, shared files and tests cut down (D-R5); the simulator stays (D-R3) | about 20 of the 134 engine tests go with L1 |
| 5 | the guide, README, `TODO.md`, tier docs, the diagram (D-R12) | |

Before each is asked about: the engine tests on the Mac and on the Jetson, in the normal build and under the
thread and address checkers; the website tests; and a review by someone who did not write it, told to break
lines and see whether a test notices.

**Must keep holding through every step:** the L0 golden hash (`9225908678382226453`), the pinned order-id
scramble, the three fingerprints of step 1 (the hand-built recording `16927473116291581158`, the long recording
`3159807493385755207`, the core after the message stream `3487144187601357933`), the 35 checks of
`test_l2a_league.py`, and the fence tests on the Jetson.

## Limits

- **Players must write C++.** The PRD's first users are "students and hobbyists who can code", and L0 was the
  mode for learning the game. Nothing replaces it.
- **No league without the L2a machine.** It plays one match at a time, 20 seconds each. On a Mac there is no
  fence, so only our own bots may play there.
- **L2b is still not a league.** After this change the site has one league.
- **No backtest on the site.** A player tries a bot at home with `l2_market`, which needs a C++20 compiler and
  CMake.
- **The house bots exist twice:** `bots.hpp` for the simulator, `l2_house.hpp` for real time. A change to the
  market has to be made in both, or the simulator stops saying anything about real time.
- **Nothing a player sees repeats from a seed any more.** A real-time match is checked by replaying its
  recording.

## Not included

These stay in [TODO.md](../TODO.md) and become most of it: L2b as a league; a home for the L2a league on the
Jetson, a cancel-all, matches longer than 20 seconds; cores set aside on the Jetson; hosting, sign-in, limits on
uploads, targets, legal.

**What leaves the to-do list with L0 and L1:** the decision about measuring the metered league from outside
Python; gVisor hosting and the sandbox's Python version; the review of the Python upload check; checking stored
strategies again after a rule changes; the difference between `obs.bids` in the kit and in the sandbox; and
five parked ideas (`on_timer`, cost tables, a faster tracer, kit wheels, a wake-up when the book changes).

## Checked

Jan 1, 2027, on the Mac, from a clean copy of `main` at `eec6e12`:

| what | result |
|---|---|
| the engine tests | 127 of 127 |
| L2a: the house bots and an example player over shared memory, 3 seconds | 42,108 orders and cancels, no house order late, the recording replays |
| L2b: the same over TCP on one machine | the recording replays |
| L2b: a client program of its own against a server | 1,883 fills, the recording replays |
| L2a as the league plays it: two bots compiled from source, six house bots, 5 seconds | replays, the house bots kept up, nothing left waiting |
| the website's L2a test (`test_l2a_league.py`) | 35 of 35 checks |
| one round-based match of 2,000 steps | 0.01 s |
| the log of the 5-second match | 9.7 MB, 1.2 MB compressed |

**Not run:** anything inside the fence, and anything between two machines. The Jetson was not connected.

Jan 2, 2027, for step 1, measured at `0087816` (the commit after it changes only this file):

| what | result |
|---|---|
| the engine tests on the Mac: normal build, thread checker, address checkers | 134 of 134 each (127 before step 1) |
| the same three builds on the Jetson | 135 of 135 each. In the normal build the six fence tests ran |
| GitHub's five checks (Linux, x86) | pass |
| GitHub's six checks after CI moved to ARM the same day, with `main` merged in (ARM with gcc 13, x86 with gcc 15) | pass, with the same three numbers on GitHub's ARM machine |
| the three pinned numbers on the Mac (ARM, Apple clang 17), on GitHub (x86, gcc 15) and on the Jetson (ARM, gcc 11) | the same |
| the long recording, replayed by a matcher the reviewer wrote from scratch, with its own log writer | the same number, the same file line for line, the same counts |
| the website tests | GitHub's two Python checks. Step 1 changes nothing of the website |

**Breaks.** One line of the engine is broken, the whole test program is run on the Mac, the line is put back.

| the tests as of | breaks | noticed by no test |
|---|---|---|
| `main` before step 1 | 13, mine | 7 |
| the first version of step 1 | 48, the reviewer's | 10 |
| the second version | 6 more, the reviewer's | 4 |
| step 1 as it is | 32: my 16 and 16 of the reviewer's | 1 |

- **What no test noticed before step 1:** fields of the real-time log (a refused order's reason, the ask sizes at
  a price move, the order type, the cancelled id, the side); the log file losing its message lines or carrying
  the wrong hash; what a maker earned and the maker's volume, live and in the replay; the rank of equal profits;
  an order exactly at the largest size or the highest price; the taker's fee rate.
- **21 of the 32 are noticed only by step 1's tests.** The long recording notices 21 of the 32, the hand-built
  log 6, the pinned state of the core 3. The four small tests and the checks of the maker's numbers notice 12,
  nine of them noticed by nothing else.
- **The 1 still not noticed:** `round_div` rounding a tie up instead of to even. Only fees and the pull to `mu`
  use it, and both are off. It is in [TODO.md](../TODO.md), with what else the review left open. (One more of
  the reviewer's 10, taking a clamp out of the config, changes nothing for any limit up to 1e12 and was left.)
- **The review came in two rounds,** by a reviewer who did not write the change. The first found the 10; the
  second found that four of the new tests could not tell what they were named for. Both are fixed.

**Not run:** the website tests on the Jetson, and anything between two machines.
