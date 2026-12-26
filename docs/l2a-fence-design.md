# L2a: an engine that survives its bots, and a fence around each bot

Dec 26, 2026 · **Built.** Both parts are measured on the Mac and on the Jetson (see the two Result sections);
the fence exists on Linux only. Covers steps 1 and 2 of [l2a-league-handoff.md](l2a-league-handoff.md). In the
design tables "measured" means run with small stand-in programs before anything was built; what the built code
does is under Result.

## The owner's answers, Dec 26

| Question | Answer |
|---|---|
| Do players hand in source code that we compile? | **Yes.** |
| A league for bots we trust first? | The owner asked instead why the fence is not simply built. It is: part 2. Still open, and nothing in steps 1 to 3 waits for it: may people the owner invites play before the fence has had its one independent review? |

## Problem

The handoff lists what a bot can do today. Three things to add to it:

| What | How it was found |
|---|---|
| **A bot can kill the engine by shrinking its own region.** It sets the region's size to zero, and the engine's next look at that ring buffer ends in a bus error. | Measured on the Jetson. The Mac refuses to resize a region. |
| **A read-only handle is not enough on Linux.** A program can open the same handle a second time through `/proc`, now for writing. The same way it reaches the handles of any other program of its user, the engine's included. | Measured on the Jetson. `ptrace_scope` protects a program's memory, not its handles. |
| **The crash in the handoff is also a way to read.** With a false capacity the engine takes memory beyond the region for an order, and its answer repeats that "order's" price, size and tag: 24 of every 64 bytes. | Read from `L2Match::order`, not run. Whether the seed is within reach was not tried. |

A handle (file descriptor) is the number a program holds for something the system opened for it. A seal is a lock
the system keeps on a piece of shared memory: once set, nobody can take it off.

## Part 1: the engine and the handles (step 1)

On the Mac and on Linux. No sudo.

```
match program ───┬── a bot's own region: orders in, answers out (the bot may write it) ──┬─── one bot
(engine, seed)   └── the feed (sealed: only the engine ever writes) ─────────────────────┘
keeps every size and its own counters in its own memory            holds these two handles, nothing else
```

| id | decision | why |
|---|---|---|
| **D-F1** | **A ring buffer's handle object keeps the capacity and its own counter in its own memory.** From shared memory it reads the other side's counter and the slots, nothing else. The same code on both ends. | Nothing the engine uses to work out an address can be changed by a bot. |
| **D-F2** | **The other side's counter is checked whenever it is read.** One that cannot be true (behind the engine's own, or more than a full ring ahead) makes an order ring read as empty and an answer ring as full; the answer is dropped, like any answer to a full ring. The engine counts this per seat. | A bot that lies about its counter loses its own orders or answers. The engine never loops on a counter, so it still never waits for a bot. What a league does to a seat that tampered is for the league's rules. |
| **D-F3** | **A slot is copied out once, and the copy is checked.** It is so today (`L2Match::order`, shared with L2b, where orders come from the network). A test feeds random bytes as orders. | A bot can rewrite a slot while the engine reads it. |
| **D-F4** | **The feed's writer keeps its count and capacity in its own memory. A reader takes the capacity once, when it joins, and never reads past it.** | One rule everywhere: no address is worked out from shared memory. The house bots read the feed inside the engine's program. |
| **D-F5** | **Regions have no names.** Linux: memory with a handle and no name (`memfd`). Mac: a one-off name that is removed at once. The engine holds the handles. | "Open seat 2's region by name" has nothing left to open. It also ends two engine programs clashing over fixed names, for L2a. |
| **D-F6** | **On Linux every region is sealed against resizing.** | The shrinking attack. Measured: a sealed region refuses it; the bot can still write its own region. |
| **D-F7** | **The feed is sealed against every later writer** (Linux; the engine maps it before the seal). **On the Mac its handle is read-only.** | Measured on the Jetson: no writable mapping, no way back through `/proc`, a write kills the writer, and the engine still writes. Measured on the Mac: a read-only handle cannot be made writable. |
| **D-F8** | **A bot is given two handles, the feed and its own region, and learns the sizes from them.** `L2aClient::connect(feed, own)`. `shm_prefix` and the region names go. | A program started separately had no way to learn its seat, the names or the sizes. Now it needs none of them. |
| **D-F9** | **The match program draws the seed itself** (62 random bits from the operating system, as the arena's are), **and the seed leaves it only with the result, after the match.** The demos keep `--seed` for runs that must repeat, and say that every program on the machine can see it. Without it they draw one. | No argument, no environment, no file and no queue ever holds the seed of a running match. An L2a match is replayed from its recording, so nobody has to choose the seed. |

### Result, part 1

**The attacks no longer work.** `engine/tests/test_l2a_hostile.cpp`, nine tests:

| A bot | Now |
|---|---|
| writes a false capacity and moves both counters (the handoff's recipe, and 20,000 random headers) | nothing outside the ring is written, and nothing from outside comes back as an "order" |
| sets a counter that cannot be true | the ring reads as empty or full, the engine counts it (`ring_faults`), and the ring works again once the counter is true |
| overwrites its whole region with random bytes for a whole live match, as a program of its own | the match ends, the feed is whole, the other seats' orders are their own and all answered, the recording replays |
| sends 20,000 orders of random bytes | each is answered or refused at the door, and the match replays |
| tries to write the feed: a writable mapping, making a mapping writable, reopening through `/proc`, a plain write | all refused; a write through its mapping ends that program only |
| tries to resize a region | refused |

- **120 engine tests pass** on the Mac and on the Jetson: normal build, thread checker, address and
  undefined-behaviour checkers. Both golden hashes are unchanged.
- **Each fix was taken out on purpose, one at a time: 20 of 20 made a test fail** on the Jetson. On the Mac 16 of
  19 did at first. The three that did not: two lines that set a flag the Mac already sets (deleted), and the
  random-bytes test, which never sent a bad order kind with otherwise good fields (it does now).

**Timing on the Jetson** (`--cores 0,1,2,3,4`, seed 42, clocks not locked; the clock steps in 32 ns):

| | before | after |
|---|---|---|
| Race, 5 runs: the faster sniper wins | 1,850 to 1,863 of about 1,858 | 1,851 to 1,866 of about 1,859 |
| Race: tick to order, median | 1,664 ns in 5 of 5 | 1,664 ns in 3 of 5, 1,696 ns in 2 |
| Race: tick to order, 99th percentile | 10.2 to 12.6 µs | 10.7 to 12.1 µs |
| Race: pairs applied in the wrong order | 0 | 0 |
| Ring benchmark, one way, median | 192 ns | 192 ns |
| Ring benchmark, messages a second (4 runs each, in turn) | 85 million | 80 million |

- **The race does not show the change. The ring benchmark is 6% slower in throughput.** It comes from the ring
  code, not from the new kind of region: the new ring code on the old regions gives 75 million. The new code does
  less work per call. My guess, not shown: a side that polls in a tighter loop takes the shared counter away from
  the other side more often. A match does not poll one ring in a loop, which fits the race being unchanged.

**What changed for the code that uses it.** `L2aClient::connect(handles)` in place of `connect(config, seat)`;
`shm_prefix` and the region names are gone; `l2a_race` and `l2_market` draw a seed unless given `--seed`;
`tp_tests some words` runs only the tests whose name contains those words.

**Not done in step 1:** nothing here stops a program from reaching another program's handles through `/proc`, or
a forked child from using the mappings it was born with. Both are part 2: a bot becomes a program of its own.

## Part 2: the fence (step 2)

Linux only: built and tested on the Jetson. No sudo as designed.

```
match program (ours: engine, watcher, house bots, the seed; other programs cannot look into it)
   │  per player: pin to a core, cap memory, close every handle but two, start inside the fence
   ▼
bubblewrap ──▶ /bot   their bot class, our main: one file, the only one it can see
               handle 3 = the feed, handle 4 = its own region; a short list of system calls; no way off its core
```

| id | decision | why |
|---|---|---|
| **D-F10** | **A player's bot is a program of its own, started fresh. Never a thread of ours, never only a fork.** One file with everything linked in (static). | A thread shares our memory, and a fork starts as a copy of it, seed included. Static, so the bot needs no other file. Measured: static linking works on the Jetson. |
| **D-F11** | **bubblewrap builds the walls:** its own user, process, network, IPC and file views (namespaces). The only file in view is the bot, read-only. It dies when the match program does. | Installed, needs no sudo, and Flatpak relies on it for the same job. Measured with a static program inside: no `/proc`, no `/home`, process numbers of its own, and a handle passed in still works. |
| **D-F12** | **An allow-list of system calls (seccomp), which bubblewrap puts on before the bot's first instruction.** On it: what a static program needs to start and to exit, memory, sleeping, reading and writing the handles it holds. Anything else ends the bot: opening a file, a socket, a new process or thread, a signal, changing its core, resizing or emptying memory it shares. Three calls the C library makes are answered instead of ending the bot: "is this a terminal?" and "where is my own file?" get "no", and advice about memory gets "done" with nothing done. The list was fixed by running our own bots under it (`engine/src/l2a_launch.cpp`). | Once started, a bot works with memory and the clock, which is a CPU register. "Before the first instruction", because a player's global objects run before our `main`. |
| **D-F13** | **One core: pinned before the start, and the allow-list forbids changing it. A bot is one thread.** | The cpuset that would do this needs sudo: only the memory and pids controllers are handed to our user (measured). Pinning, plus no new threads, gives the same. |
| **D-F14** | **Memory is capped by a limit on address space, set before the start.** | No sudo, and a bot cannot touch what it cannot map. |
| **D-F15** | **The match program makes itself unreadable to other programs of its user** (not dumpable), before it draws the seed. | Measured: this closes the way to its handles through `/proc`. Its memory is closed today only by a system setting nobody chose. |
| **D-F16** | **The house bots stay threads of the match program.** | They are ours and are given the seed. D-F11 and D-F15 keep players out of that program. |
| **D-F17** | **One function starts a fenced bot.** `l2a_race --fence` uses it; the league's runner will. | The timing test and the league then run the same code. |
| **D-F19** | **A bot says hello when it has joined, and the match can wait for that** (`L2aEngine::wait_joined`, up to a timeout). A hello is not an order and is never answered. | A program of its own takes a moment to start. A match that began without it would hand it ticks that are already over. A bot that never says hello delays the start by the timeout and no more. |
| **D-F18** | **The fence is accepted only if the race cannot tell.** `l2a_race` with the bots fenced and not: time from tick to order, and who wins. If the fence costs more than two runs without it differ, it is not good enough. | The tiers design ruled gVisor out on timing without measuring. The fence gets the same test, measured. |

### Result, part 2

**From inside the fence.** A probe of ours is started as a bot and tries one thing per run, inside the fence and,
as a control, without it (`engine/tests/test_l2a_fence.cpp`, `engine/apps/l2a_fence_probe.cpp`). On the Jetson:

| A bot tries | Without the fence | Inside the fence | Stopped by |
|---|---|---|---|
| to open any file | works | the bot is ended | D-F12; and there is no file (D-F11) |
| to open a rival's region through `/proc` | works | ended | D-F12, D-F11 |
| a signal to the match program | works | ended | D-F12 |
| the network | works | ended | D-F12 |
| a second program, a second thread | works | ended | D-F12 |
| to leave its core | works | ended; it may run on 1 core | D-F13 |
| half a gigabyte of memory | works | refused | D-F14 |
| to become another program | works | refused: there is none to become | D-F11 |
| to empty its region's pages under the engine (two ways) | works | ended; or nothing happens | D-F12 |
| to write the feed | refused | refused | the seal (D-F7) |
| to shrink its own region | refused | ended | the seal (D-F6), D-F12 |
| to read the match program's memory, or attach to it | refused here | ended | a system setting; D-F12 |

- **A fenced bot holds its two handles and nothing else,** was told nothing (no arguments, and of the
  environment only that it is in `/`), sees no file but itself and no program but itself, and is gone within a
  moment of the match program dying.
- **Once the match program hides itself, the way to its handles through `/proc` is refused even to a program
  outside the fence** (D-F15).
- **Bots started as programs play a match:** two example bots, fenced, against the six house bots; they join,
  quote, leave by themselves when the feed says the match is over, and the recording replays.
- **126 engine tests pass** on the Mac and on the Jetson, in the normal build and under the thread, address and
  undefined-behaviour checkers. In a checker build the lines that need the fence are not judged: such a bot
  cannot be linked into one file.
- **Each part was taken out on purpose: 17 of 17 made a test fail** on the Jetson. One more was not noticed and
  need not be: with resizing allowed on the list, the seal still refuses it.

**The race cannot tell** (D-F18). `l2a_race --cores 0,1,2,3,4 --seed 42` on the Jetson, its three bots started
as programs, in turn fenced and not. Seven runs each, over two sittings:

| | not fenced | fenced |
|---|---|---|
| The faster sniper wins | 1,825 to 1,860 of about 1,850 | 1,838 to 1,862 of about 1,855 |
| Tick to order, median | 1,568 to 1,696 ns | 1,568 to 1,664 ns |
| Tick to order, 99th percentile | 9.0 to 11.5 µs | 8.8 to 10.9 µs |

- The difference between fenced and not is smaller than the difference between two runs of either. One run of
  twenty-six was disturbed (not fenced, the first after a build: 99th percentile 149 µs).
- Bots as programs race as the forked bots of step 1 did (median 1,664 to 1,696 ns there).

**Found while building it:**
- bubblewrap's own keeper inside the fence wears the same list, so the list has the one call it needs to wait
  for the bot.
- bubblewrap tells a bot where it is (`PWD`). Inside the fence that is always `/`.
- The Jetson's kernel log names every refused call, which is how the list was fixed without a tracing tool.
- A checker build opens a handle of its own inside a bot, so there the list of handles is checked less strictly.

**Who stops what.** Every row gets a test that tries it from inside the fence (the handoff's "done when").

| A bot tries to | Stopped by |
|---|---|
| crash the engine or read its memory through its own region | D-F1 to D-F4, D-F6 |
| use another seat's region, or write the feed | D-F5, D-F7, D-F8, and from inside the fence D-F11 |
| learn the seed | D-F9, D-F10, D-F11, D-F15 |
| stop or kill a rival or the engine | D-F11 (it sees no other program), D-F12 (no signals) |
| slow rivals: threads, other cores, memory | D-F12, D-F13, D-F14 |
| reach files or the network | D-F11, D-F12 |
| leave orders resting after it dies | not here: [TODO.md](../TODO.md) item 1 |
| attack us while we compile it | step 3 |

## Rejected

- **A user account per bot** (the to-do list's earlier idea). Creating and switching users needs sudo, and it
  stops neither the shrinking nor the crash.
- **A read-only handle or file permissions alone for the feed.** Measured: not enough on Linux.
- **Catching the bus error in the engine.** A signal handler in the thread that decides who was first, and no safe
  way to go on afterwards.
- **Checking the header but leaving it in shared memory.** A bot can change it between the check and the use.
- **nsjail, isolate, firejail.** Not installed; installing needs sudo. bubblewrap is there.

## Limits, and not included

- **Step 1 is not a fence.** After it, on Linux, bots that are forks of one program (`l2a_race`) can still reach
  each other's handles through `/proc`, and hold every mapping their parent had. That closes in step 2.
- **A bot can make the watcher's look at its own ring buffer slow** by writing to it without pause: the memory
  then has to travel between two cores each time. That delays every seat's stamp alike. Not measured; it will be,
  with D-F18.
- **A bot can empty its own region** (punch a hole in it). Measured: the engine reads zeros and goes on.
- **The fence is made of kernel features, so it is as good as the kernel.** CPU faults of the Spectre kind between
  programs on one machine were not looked at.
- **The Mac has no fence.** It runs our own bots only.
- **Without a message cap one seat can stall a match:** 70 ms behind, measured by the review of step 1 on the
  Mac. The engine's own default is still no cap, for our demos and tests. The league's match program always
  sets one, and since the second review what is over the cap is not read at all
  ([league design](l2a-league-design.md), D-G6).
- **Emptying its region's pages** makes the engine's next look at them wait for the kernel. Inside the fence it
  is refused (see Result, part 2). Its effect on timing without the fence was not measured.
- **The system-call list was fixed with our own bots.** A player's bot that uses a part of the C++ library ours
  do not may be ended by a call nobody thought of. The match page says when the fence ended a bot.
- **Not here:** orders left by a bot that died, and cancel-all ([TODO.md](../TODO.md) item 1); isolated cores and
  locked clocks (item 2, the owner with sudo; the fence does not replace them); compiling what a player hands in
  (step 3); the league (step 4); the independent review (step 5).

## What a player will notice

One thread. No files, no network, and what it prints goes nowhere. It may sleep. It is handed the feed and its own
ring buffers, as now.

## Measured for this note

Stand-in programs, not the engine. Jetson: kernel 5.15.148-tegra, glibc 2.35, bubblewrap 0.6.1. Mac: Darwin 24.5.

| Tried | Mac | Jetson |
|---|---|---|
| Open a region by name after the name is removed | refused | refused |
| Map a read-only handle writable, or make the mapping writable later | refused | refused |
| Write through a read-only mapping | the writer is killed | the writer is killed |
| Reopen a read-only handle for writing, through `/proc` | (no `/proc`) | **works, and the owner sees the write** |
| Shrink a region through its writable handle | refused | **works, and the owner dies of a bus error on its next read** |
| The same on a region sealed against resizing | | refused; the region can still be mapped and written |
| A feed sealed against later writers: map writable, make writable, `write`, reopen through `/proc`, shrink | | all refused; the owner still writes and the reader sees it |
| Punch a hole in a sealed region | | works; the owner reads zeros and survives |
| Another program of the same user reads and writes a program's region through `/proc` | | **works**; refused once the owner is not dumpable |
| Another program of the same user opens a program's memory | | refused (`ptrace_scope` is 1) |
| A static program inside bubblewrap with only itself in view | | runs; no `/proc`, no `/home`, a handle passed in is there |

Manuals relied on, not yet tried here: `bwrap(1)` for `--seccomp`, `seccomp(2)`, `prctl(2)` (`PR_SET_DUMPABLE`),
`setrlimit(2)` (`RLIMIT_AS`), `memfd_create(2)` and `fcntl(2)` for the seals.

## Reviewed

An independent review of step 1, Dec 26, with the task of breaking it. It found no way for a bot's writes to
move the engine off its own memory: a hostile writer against the ring and the feed for 12 seconds, every load
from shared memory read for use as an address or a bound, the Mac's handles tried eleven ways. What it did find:

| what it found | what was done |
|---|---|
| With no message cap, one seat puts the whole match 70 ms behind and grows the engine by 100 MB a second. Older than this change. | The league always has a cap; see Limits. |
| On the Mac a region's name could be guessed for the moment it exists: opened and written in 1,095 of 1,200 tries. | The name is 96 random bits. |
| The live test with the vandal passed while answers went to the wrong seat, and while the engine read outside the ring (only the single-threaded test caught that). | The honest seat checks that every answer is its own; the random-bytes test checks who each answer goes to. A break of each is caught now. The ring's own tests remain the ones that catch a read outside it. |
| Emptying a region's pages was listed as harmless; it makes the watcher wait on a bot. | Refused inside the fence, with two attempts in the probe. |
| The design note listed two tests that did not exist, and said the race's forked bots close what is not theirs. | The race's bots are programs of their own now (part 2), where both are tested. |
| `--seed` with a negative number silently drew a fresh seed; a check on seals could not fail. | Fixed. |

Part 2 was reviewed together with the compile step and the league, on the Jetson: see
[league design](l2a-league-design.md), Reviewed. It found no way out of the fence. What it did find, a flood
that put the whole match behind, was in the engine's message cap, and is fixed there.
