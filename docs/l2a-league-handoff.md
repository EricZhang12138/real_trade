# Handoff: L2a as a league on the website

Dec 26, 2026 · **A brief for whoever builds this.** None of it is built. It records what exists, what the owner has
and has not decided, what a hostile bot can do today, and a suggested order of work.

## The task

Make L2a a league on the arena website. A player hands in a C++ bot; it plays real-time matches against the house
bots and other players on our machine; the website shows results, ratings and recordings, as it does for `l0` and
`l1m`.

The real-time engine is built. What is missing is everything around running a stranger's compiled program on our
machine safely and fairly. That is the heart of the task and the place to start.

The setup the owner asked for, in one line: **each bot is its own program on its own core, and rules set per bot
say what it may touch: its own two ring buffers, the market data to read, and nothing else.**

Not part of this task: L2b on the website (players run their own program and connect to our gateway, so nothing is
uploaded), the length of a match, and changes to the market itself. See "Other open threads".

## Read first

| What | Where |
|---|---|
| The live to-do list. Items 1 and 2 are this work | [TODO.md](../TODO.md) |
| What L2a is meant to be, and why not gVisor there | [execution-tiers-design.md](execution-tiers-design.md), section 5 |
| How arrival order is decided (watcher and matcher) | [l2a-watcher-design.md](l2a-watcher-design.md) |
| House bots as L2 programs; what a bot does when it is held up | [l2-house-bots-design.md](l2-house-bots-design.md) |
| What the feed carries at each data level; the message cap | [data-levels-design.md](data-levels-design.md) |
| Why the seed must stay secret; the numbers on orders | [hidden-price-design.md](hidden-price-design.md), [order-numbers-design.md](order-numbers-design.md) |
| How the Python sandbox was attacked and reviewed: the pattern to copy | [sandbox-metering-design.md](sandbox-metering-design.md), "Reviewed" and "Limits" |
| How leagues work on the website | [arena-leagues-design.md](arena-leagues-design.md) |
| Why real-time tests say "too busy" instead of failing | [realtime-tests-design.md](realtime-tests-design.md) |
| Reaching the Jetson, copying code there and building | [l2a-handoff.md](l2a-handoff.md) (historical; its "SSH" part still holds) |

## What exists

| Piece | Where | Note |
|---|---|---|
| Real-time engine: a watcher thread stamps arrivals, a matcher thread matches | `engine/src/l2a_engine.cpp`, `engine/src/l2_match.cpp`, `engine/include/tp/l2a_engine.hpp` | creates all shared memory; never waits for a bot |
| One shared-memory region per bot: an order ring buffer (the bot writes) and an answer ring buffer (the bot reads) | `engine/include/tp/spsc_ring.hpp`, `engine/include/tp/shm.hpp` | named `<prefix>_p<seat>` |
| The market data feed: one log for the whole match. The engine appends, every bot reads from its own position | `engine/include/tp/broadcast_log.hpp` | named `<prefix>_md`; readers never write to it |
| Bot SDK: subclass `L2aBot`, override `on_tick`, `on_trade`, `on_fill` and so on; `L2Book` rebuilds the book | `engine/include/tp/l2a_sdk.hpp` | busy-polls; `on_idle()` lets a bot rest |
| House bots as L2 programs | `engine/include/tp/l2_house.hpp` | they are given the match seed |
| Recording and exact replay | `L2aTape`, `l2a_replay()` in `engine/include/tp/l2_match.hpp` | the recording, not the seed, reproduces an L2a match |
| Message cap per bot | `L2aConfig::max_msgs_per_sec` | off by default |
| Demos | `engine/apps/l2_market.cpp` (house bots and one example player, all threads of one program), `engine/apps/l2a_race.cpp` (forks bots onto chosen cores) | |
| Tests | `engine/tests/test_l2a.cpp`, `test_l2_house.cpp`, `pace.hpp` | 111 engine tests in all |
| Website leagues | `arena/src/arena/`: `config.py` (`LEAGUES`), `scheduler.py`, `worker.py`, `models.py`, `web/app.py` | only `l0` and `l1m`; no L2 code |

Two gaps follow from the table:

- **No bot is a program of its own yet.** Every bot today is a thread, or a forked child that inherits `L2aConfig`
  in memory. A program started separately has no way to learn its seat, the region names or their sizes.
- **The website stores a strategy as Python text,** and one active strategy plays every league. A C++ bot needs its
  own kind of entry.

## What the owner has decided

| Decision | Status |
|---|---|
| No player is told the price, in any tier. The match seed gives the whole price path, so it stays secret until the match is over. | decided, Dec 24 |
| L2a keeps one ring buffer per bot. | decided |
| gVisor is for the Python tiers. For L2a the tiers design rules it out because of timing. | in the design; a judgement, never measured |
| Players hand in **source code that we compile**, not a ready-made program. | recommended to the owner on Dec 26, who answered "cool" and moved on. **Confirm before building the upload path.** |
| First a league for bots we trust; public uploads only once the fence is built and reviewed. | proposed on Dec 26, not answered. **Ask.** |
| The message cap for the league; a cap on the house market maker's unanswered quotes | open, the owner's call ([TODO.md](../TODO.md) item 1) |
| Locking CPU speed, isolating cores, moving interrupts off them | needs the owner at the Jetson with sudo ([TODO.md](../TODO.md) item 2) |

## What a bot can do today

All bots run as one user and nothing separates them. Read from the code unless it says measured.

| A player's program can | Because | What stops it |
|---|---|---|
| Send orders as another seat, take another seat's answers, overwrite the market data | every region is opened by name with read and write access (`ShmRegion::open`: `O_RDWR`, mapped `PROT_READ \| PROT_WRITE`), and the names follow a fixed pattern | hand each bot only its own handles; map the feed read-only |
| **Crash the engine with one write** (measured on the Mac, Dec 26) | a ring buffer keeps its capacity in the shared header and reads it on every push and pop. Set the capacity to 2^40 and move the two counters, and the engine's next push of an answer is killed by a segmentation fault | keep the capacity on the engine's side and check every counter read from a bot's region. **No fence helps here: a bot has to be able to write its own region.** |
| Probably read or write engine memory outside its region the same way | same cause; not tried | same fix |
| Learn the match seed, and with it the hidden price | the demo takes `--seed` on the command line, which `ps` shows to every program. In `l2_market` the player is a thread of the same program as the house bots, which hold the seed. Between separate programs the Jetson's `kernel.yama.ptrace_scope` is 1, which blocks reading an unrelated program's memory, but nobody chose that setting for this | no seed in arguments, the environment or readable files; players never in one program with the house bots; a private view of other programs |
| Stop or kill a rival's program, or the engine | same user, so signals are allowed | separate users or a private view of other programs |
| Slow rivals down | it can start threads, move to other cores (`sched_setaffinity`) and use up memory | cpuset; caps on processes and memory |
| Reach files and the network | nothing forbids it | an empty file view and no network |
| Leave orders resting after it dies | nothing cancels a bot's orders when it disappears ([TODO.md](../TODO.md) item 1) | protocol work |
| Attack while we compile it (include our files, a compile that never ends) | applies once we compile what players hand in | compile inside the same kind of fence, with limits |

What already holds: the engine never waits for a bot (a full answer ring drops the answer, `L2aEngine::ack`), an
invalid order never reaches the match, and a recording replays exactly.

To repeat the crash: open a bot's region by name, write `1 << 40` into its second 8 bytes (the capacity) and
`(1 << 34) + 7` into the 8 bytes at offset 64 and at offset 128 (the two counters). Then let the engine side call
`try_push`.

## The fence

The usual name is process sandboxing. It is the set of Linux features that containers are made of, without the
extra layer gVisor adds.

| Feature | Use here |
|---|---|
| cpuset (CPU pinning) | one core per bot, which it cannot leave |
| seccomp | an allow-list of system calls. After start-up a bot needs almost none: its memory is already mapped and the clock is a CPU register |
| namespaces | no files, no network, no other programs in view |
| cgroups, version 2 | caps on memory and on the number of processes |

Measured on the Jetson on Dec 26 (kernel 5.15.148-tegra, Ubuntu 22.04.5, 6 cores, 7 GB):

| Check | Result |
|---|---|
| seccomp with filters; user, process, network and IPC namespaces; cgroups with cpuset, memory and pids | all in the kernel |
| cgroups version 2 mounted, controllers `cpuset cpu io memory hugetlb pids` | yes |
| Unprivileged user namespaces | on |
| `bwrap` (bubblewrap), `unshare`, `systemd-run`, `setpriv` | installed |
| `nsjail`, `isolate`, `firejail` | not installed. Installing needs sudo, so the owner |
| Compiler | g++ 11.4.0 and cmake; no clang |
| Isolated cores | none ([TODO.md](../TODO.md) item 2 is not done) |

The fence is Linux-only, so it is built and tested on the Jetson. Everything else also runs on the Mac.

The tiers design gave timing as the reason against gVisor, so the fence has to pass the same test: run `l2a_race`
with and without it and compare the time from tick to order and who wins. If the fence costs more than the spread
between two runs without it, it is not good enough.

## A suggested order

A suggestion, not a plan the owner has approved. Each step is its own pull request.

| Step | What | Done when |
|---|---|---|
| 0 | A short design note in `docs/`, decisions in a table, and the owner's answers to the two "confirm" rows above | the owner says go |
| 1 | The engine survives a hostile region: the capacity is kept on its own side and counters are checked. Each bot gets only its own handles and the feed read-only. No seed in arguments or files | a test tries each attack in the table and fails before the change; the golden hashes are unchanged; it passes on the Mac and the Jetson |
| 2 | A bot as a program of its own, started by a launcher inside the fence | every row of the attack table has a test that tries it from inside; the race timing with and without the fence is in the design note |
| 3 | Compiling what a player hands in: our `main`, their bot class, one fixed compiler and settings, inside a fence with limits on time and memory | a hostile source file cannot read our files or hang the build |
| 4 | The league: a runner on the Jetson, results and recordings back to the website, a league `l2a`, a C++ kind of strategy, seats rotated between cores | a trusted bot plays a rated match started from the website |
| 5 | An independent review that attacks steps 1 to 3, then the owner's decision on public uploads | what the review found is closed or listed under "Limits" |

Notes on the steps:

- **Step 1 needs no Linux and no sudo,** and it closes the worst hole. It is the right first pull request.
- **Their class, our `main`.** If we compile the player's bot class into a `main` that we wrote, the player never
  writes start-up code, and the seat, the handles and the pinning stay ours.
- **The house bots are ours.** They can stay in one trusted program, as long as no player's program can read its
  memory.
- **Core 3 beats core 2** about 55 to 45 between equal bots on the Jetson, so seats have to rotate
  ([l2a-watcher-design.md](l2a-watcher-design.md)).

## Rules of this project

The owner's, with the reason where it is not obvious.

- **Design first, and short.** For a bigger change write a short note in `docs/` with the decisions in a table, and
  get a go-ahead before writing code.
- **Work on a branch, open a pull request, ask before merging to `main`.** A yes for one pull request does not
  cover the next. All six checks count. (A macOS check that was allowed to fail on purpose was taken out on
  Jan 2, 2027. Since that day the checks run on GitHub's Linux ARM machine, with the plain engine tests and the
  address checkers on x86.)
- **Short answers in plain words, and explain jargon.** Say "data level 2", never "Level 2": L0, L1 and L2 are the
  tiers. Say "step" for time and "tick" for the unit of price; the code says `tick` for both.
- **Measure before claiming, and say plainly what was not tested.**
- **For how real markets or tools work, look it up and give the source.**
- **Never run two engine programs at once** (`tp_tests`, the demos). They share fixed shared-memory names and
  ports and fail falsely. Another session may be working in the same folder, so check before running.
- **Run the thread checker on Linux as well as the Mac.** It has found real races only there.
- **The golden hashes must not change** unless on purpose and written down: L0 `9225908678382226453`,
  L1 `6411077076013563032`.
- **For every new test, break the product on purpose** and see that the test fails. Get an independent review
  before asking to merge: on Dec 24 and 25 each review found real defects in work already called done.
- **Never call a sandbox proven.** List what was tried and what was not.
- **[TODO.md](../TODO.md) is the only to-do list.** Update it; do not start another.
- **On the Jetson** the folder `~/trading_games` is the owner's: leave it alone and use a scratch folder. Run
  timing tests one at a time. Anything with sudo needs the owner.
- **Stop only programs you started.** Before deleting data, look at it first, as a step of its own.
- **The tiers diagram has two copies that must match:** `docs/Diagram/trading-tiers-map.html` and the owner's
  organiser copy. Update both if L2a's picture changes.

## State on Dec 26, 2026

- Before this note's own pull request, `main` was at `ca95201` with no pull request open.
- All four tiers are built in the engine. The website runs `l0` and `l1m`.
- Three data levels (pull request 13) and scrambled order numbers (pull request 14) landed on Dec 25.
- The local website data folder `arena/arena_data` is older than the data levels and no longer fits the code. It
  holds demo data only. Resetting it needs the owner's yes.
- Two web servers may still be running on the owner's Mac from earlier sessions, on ports 8001 and 8002. Neither is
  yours to stop.

## Other open threads

Raised by the owner on Dec 25 and 26. None is approved and none belongs to this task, but each touches it.

- **Matches of about 30 minutes.** The L2a feed keeps the whole match in memory. By `md_needed()`, 10 seats at
  1,000 messages a second each need about 3.5 GB for 30 minutes (computed, not run). A long L2a match needs a low
  cap, or a feed that does not keep everything.
- **A more lifelike market:** more orders resting in the book, a price whose volatility changes, a market maker
  that reacts. Each of these changes the golden hashes.
- **A league picker** for the website's "Run a round" button, which today runs every league at once.
