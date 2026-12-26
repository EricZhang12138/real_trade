# L2a: an engine that survives its bots, and a fence around each bot

Dec 26, 2026 · **A design for the owner's go-ahead. None of it is built.** Covers steps 1 and 2 of
[l2a-league-handoff.md](l2a-league-handoff.md). "Measured" means run today with small stand-in programs, on the
Mac or on the Jetson. Everything else is read from the code or from the manuals, and says so.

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
| **D-F1** | **A ring buffer's handle object keeps the capacity and its own counter in its own memory.** From shared memory it reads the other side's counter and the slots, nothing else. The same code on both ends. | Nothing the engine uses to work out an address can be changed by a bot. It is also one shared read less per message. |
| **D-F2** | **The other side's counter is checked whenever it is read.** One that cannot be true (behind the engine's own, or more than a full ring ahead) makes an order ring read as empty and an answer ring as full; the answer is dropped, like any answer to a full ring. The engine counts this per seat. | A bot that lies about its counter loses its own orders or answers. The engine never loops on a counter, so it still never waits for a bot. What a league does to a seat that tampered is for the league's rules. |
| **D-F3** | **A slot is copied out once, and the copy is checked.** It is so today (`L2Match::order`, shared with L2b, where orders come from the network). A test feeds random bytes as orders. | A bot can rewrite a slot while the engine reads it. |
| **D-F4** | **The feed's writer keeps its count and capacity in its own memory. A reader takes the capacity once, when it joins, and never reads past it.** | One rule everywhere: no address is worked out from shared memory. The house bots read the feed inside the engine's program. |
| **D-F5** | **Regions have no names.** Linux: memory with a handle and no name (`memfd`). Mac: a one-off name that is removed at once. The engine holds the handles. | "Open seat 2's region by name" has nothing left to open. It also ends two engine programs clashing over fixed names, for L2a. |
| **D-F6** | **On Linux every region is sealed against resizing.** | The shrinking attack. Measured: a sealed region refuses it; the bot can still write its own region. |
| **D-F7** | **The feed is sealed against every later writer** (Linux; the engine maps it before the seal). **On the Mac its handle is read-only.** | Measured on the Jetson: no writable mapping, no way back through `/proc`, a write kills the writer, and the engine still writes. Measured on the Mac: a read-only handle cannot be made writable. |
| **D-F8** | **A bot is given two handles, the feed and its own region, and learns the sizes from them.** `L2aClient::connect(feed, own)`. `shm_prefix` and the region names go. | A program started separately had no way to learn its seat, the names or the sizes. Now it needs none of them. |
| **D-F9** | **The match program draws the seed itself** (62 random bits from the operating system, as the arena's are), **and the seed leaves it only with the result, after the match.** The demos keep `--seed` for runs that must repeat, and say that every program on the machine can see it. Without it they draw one. | No argument, no environment, no file and no queue ever holds the seed of a running match. An L2a match is replayed from its recording, so nobody has to choose the seed. |

**Tests.** Each has to fail with its fix taken out (the project's rule).

- The handoff's recipe (false capacity, moved counters), on a ring buffer with guard bytes around it: nothing
  outside is written, and a value planted next to it never comes back in an answer.
- Every kind of impossible counter: reads as empty or full, is counted, and the ring works again once it is true.
- A live match in which one seat overwrites its whole region with random bytes throughout: the other seats' orders
  are all answered and the recording replays.
- No region can be opened by name. A forked bot that closed the rest holds two handles.
- The feed cannot be mapped writable, made writable afterwards, or reopened for writing (Linux).
- Linux: shrinking a region is refused.
- `bench_ring` and `l2a_race` before and after, on both machines. Both golden hashes unchanged. The thread checker
  on both machines.

**What changes in the code:** about 15 places that call `connect(config, seat)`, in tests and demos; `bench_ring`;
the children that `l2a_race` forks close the other seats' handles.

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
| **D-F12** | **An allow-list of system calls (seccomp), which bubblewrap puts on before the bot's first instruction.** On it: what a static program needs to start and to exit, memory, sleeping. Anything else kills the bot: opening a file, a socket, a new process or thread, a signal, changing its core, resizing memory it shares. We fix the list by running our own bots under it. | Once started, a bot works with memory and the clock, which is a CPU register. "Before the first instruction", because a player's global objects run before our `main`. |
| **D-F13** | **One core: pinned before the start, and the allow-list forbids changing it. A bot is one thread.** | The cpuset that would do this needs sudo: only the memory and pids controllers are handed to our user (measured). Pinning, plus no new threads, gives the same. |
| **D-F14** | **Memory is capped by a limit on address space, set before the start.** | No sudo, and a bot cannot touch what it cannot map. |
| **D-F15** | **The match program makes itself unreadable to other programs of its user** (not dumpable), before it draws the seed. | Measured: this closes the way to its handles through `/proc`. Its memory is closed today only by a system setting nobody chose. |
| **D-F16** | **The house bots stay threads of the match program.** | They are ours and are given the seed. D-F11 and D-F15 keep players out of that program. |
| **D-F17** | **One function starts a fenced bot.** `l2a_race --fence` uses it; the league's runner will. | The timing test and the league then run the same code. |
| **D-F18** | **The fence is accepted only if the race cannot tell.** `l2a_race` with the bots fenced and not: time from tick to order, and who wins. If the fence costs more than two runs without it differ, it is not good enough. | The tiers design ruled gVisor out on timing without measuring. The fence gets the same test, measured. |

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
  each other's handles through `/proc`. That closes in step 2.
- **A bot can make the watcher's look at its own ring buffer slow** by writing to it without pause: the memory
  then has to travel between two cores each time. That delays every seat's stamp alike. Not measured; it will be,
  with D-F18.
- **A bot can empty its own region** (punch a hole in it). Measured: the engine reads zeros and goes on.
- **The fence is made of kernel features, so it is as good as the kernel.** CPU faults of the Spectre kind between
  programs on one machine were not looked at.
- **The Mac has no fence.** It runs our own bots only.
- **Not measured yet:** anything in part 2 beyond the stand-in programs. In particular the allow-list is a
  design, and D-F15 rests on one probe.
- **Not here:** orders left by a bot that died, and cancel-all ([TODO.md](../TODO.md) item 1); isolated cores and
  locked clocks (item 2, the owner with sudo; the fence does not replace them); compiling what a player hands in
  (step 3); the league (step 4); the independent review (step 5).
- **The tiers diagram** (both copies) gets the fence when step 2 is built.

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
