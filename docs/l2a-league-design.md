# L2a as a league: from a player's source file to a rated match

Dec 26, 2026 · **Built.** Steps 3 and 4 of [l2a-league-handoff.md](l2a-league-handoff.md). Follows
[l2a-fence-design.md](l2a-fence-design.md), which makes the engine survive its bots and puts each bot inside a
fence. Measured on the Mac (no fence there) and on the Jetson (see Result).

## Problem

Two things were missing between a player and a real-time match. A player hands in source code, and compiling a
stranger's source is itself a way in: it can name any file to include, and it can be written never to finish.
And the website runs on one machine while the match has to be played on another, the one with the cores set
aside for it, without the seed of a running match ever leaving that machine.

## Design

```
the website (arena)                        the L2a machine (the Jetson)
  upload a C++ bot ───── source ─────▶  l2a_host.py build ─▶ g++ inside a fence ─▶ one program, kept under the
                                                                                    hash of its source
  run a round ────────── a job ──────▶  l2a_host.py match ─▶ l2a_match: house bots (its threads)
                                                                         + each player's program, fenced, on its core
  result, log, ratings ◀─ one line of JSON, then the log ──   the seed is drawn here and comes back with the result
```

| id | decision | why |
|---|---|---|
| **D-G1** | **A hand-in is one file that defines `class Bot : public tp::L2aBot`.** We compile it with our own `main` (`engine/apps/l2a_bot_main.cpp`), one compiler and one set of flags (`g++ -std=c++20 -O2 -static`). A bot is built from our headers alone; no library of ours is linked into it. | Their class, our main: start-up, the handles and the core stay ours. The example in `engine/examples/` is built exactly this way, so the path players use is the path the tests use. |
| **D-G2** | **The compile runs in a fence of its own:** bubblewrap, no network, and in view only the compiler's own folders (`/usr/bin`, `/usr/lib`, `/usr/include`), our headers and a folder holding the one source file. | A source file can name any file to include, and the assembler can be told to read one too. Inside, none of ours exists. What is in view a player can read, so nothing of ours may be kept in those folders. |
| **D-G3** | **The compile has limits:** 60 seconds by the clock, then everything it started is killed; 60 seconds of processor time, 3 GB of address space and 64 MB per written file for each of its processes. | A file can be written so that compiling it never ends, or eats the machine. |
| **D-G4** | **A built bot is kept under the hash of its source.** The same text is compiled once. The 500 used last are kept; one that was thrown away is built again when it is needed. | The upload compiles it to check it; the match then finds it ready. A player can hand in any number of different files. |
| **D-G5** | **One program plays one match: `l2a_match`.** The house bots are its threads. Each player's bot is a program it starts inside the fence, on the core it was given. It makes itself unreadable to other programs, draws the seed, waits up to 10 seconds for the bots to join, plays, checks that the recording replays, and prints one line of JSON. | Everything that knows the seed is one program of ours, and nothing reaches into it ([fence design](l2a-fence-design.md), D-F9, D-F15, D-F16). |
| **D-G6** | **A league match always has a message cap, the same for every seat: 10,000 a second by default, as a steady rate** (one message every 100 µs, up to 100 at once). **What a seat sends faster than that is not read: it waits in the seat's own ring buffer,** and when that is full the bot's sends fail. The result says, seat by seat, how much was still waiting at the end. | Without a cap one seat can put the whole match 70 ms behind (the review of step 1). And refusing the excess message by message, as the engine did until this review, let a flood do the same with a cap in place (see Reviewed). The cap has to leave the house bots room: see Result. The number is the owner's to change (`TP_L2A_MAX_MSGS_PER_SEC`). |
| **D-G7** | **The website reaches the machine through one command** (`TP_L2A_CMD`): the tool itself, or `ssh` to it. The source goes over on standard input, the answer is one line of JSON followed by the log. One thing at a time on the machine, by a lock: a match is never played while a compile, or another match, has the processor. | No new service, no open port, no queue. Nothing of a player's is ever on a command line. A compile next to a match would disturb its timing. |
| **D-G8** | **The website never holds the seed of a running match.** It stores the match with seed 0 and fills the seed in from the result. | Whoever has the seed has the hidden price ([hidden price](hidden-price-design.md), D-P10). |
| **D-G9** | **A strategy has a kind: Python, or a C++ bot. A league plays one kind.** `l0` and `l1m` play Python, `l2a` plays C++. A player may have one of each competing. | A C++ bot cannot play a Python league, nor the other way round. One per kind keeps the rule against colluding with yourself. |
| **D-G10** | **Uploading a C++ bot means: it compiles.** It is not run, and there is no backtest on the website. | A real-time match needs the machine and its cores. To try a bot, a player runs the engine's `l2_market` at home. |
| **D-G11** | **Players rotate through the cores:** the order of players in a round is random, and who gets which core moves on by one with every match. | Equal bots do not get equal cores: core 3 beats core 2 about 55 to 45 on the Jetson ([watcher design](l2a-watcher-design.md)). |
| **D-G12** | **A match that cannot be trusted is stored as not played, with the reason, and rates nobody:** a bot no longer compiles, the machine does not answer, the feed was not whole, the recording does not replay, the engine fell behind (so who was first cannot be trusted), or the match was played without the fence where the fence is asked for. | A rating must not move on a match nobody can check. |
| **D-G13** | **What went wrong for a seat is shown on the match page and changes nothing else:** its bot did not join, its program ended early or was stopped by the fence, it wrote where only the ring buffer's own code should, or messages of its were still waiting at the end. The page also says when the machine was too busy for the house bots. | What a league does to a seat that tampered is for the league's rules, which the owner has not set. |
| **D-G14** | **In production the website refuses to start with the fence switched off** (`TP_L2A_FENCE=off`). | That switch is for our own bots on a machine without a fence, a Mac. |

Rejected:
- **A system-call list for the compiler,** as for a bot. A compiler starts other programs and opens many files;
  a list wide enough for that stops little. Its fence is what it can see, and its limits.
- **Sending the seed with the job,** so the website can choose it. Nobody needs to choose it: an L2a match is
  replayed from its recording.
- **A service on the L2a machine that the website talks to over the network.** One more thing listening, for
  nothing a command does not do.
- **Compiling on the website's machine.** The program has to be built for the machine it runs on, and the fence
  is there.

## Settings

| setting | default | |
|---|---|---|
| `TP_L2A_CMD` | not set: no L2a league | the command that runs `engine/tools/l2a_host.py` on the L2a machine |
| `TP_L2A_FENCE` | `on` | `off` only for our own bots on a machine without a fence |
| `TP_L2A_TICKS`, `TP_L2A_TICK_NS` | 20,000 and 1 ms: 20 seconds | the length of a match |
| `TP_L2A_MAX_MSGS_PER_SEC` | 10,000 | the cap of D-G6 |
| `TP_L2A_BOT_CORES`, `TP_L2A_WATCH_CORE`, `TP_L2A_MATCH_CORE` | not pinned | on the Jetson: `1,2,3`, `0`, `4` |
| `TP_L2A_PLAYERS_PER_MATCH` | as many as there are bot cores, else 2 | |
| `TP_DATA_LEVEL_L2A` | 2 | how much of the book the feed carries |

## Result

**A hostile source file** (`engine/tools/test_l2a_host.py`, on the Jetson):

| A source file | Compiled without the fence | Compiled inside it |
|---|---|---|
| includes a file of ours | compiles: it read the file | refused: no such file |
| has the assembler read a file of ours | compiles | refused |
| includes `/etc/passwd`, `/proc/self/environ`, `/dev/urandom`, an ssh key, a file elsewhere under `/usr` | | no such file, each of them |
| expands to a thousand million statements | | stopped at the time limit; nothing of it is left running |
| asks for a quarter-gigabyte program, or for gigabytes of compiler memory | | refused |

- What comes out is one program that needs no other file. A file that is not a bot, has a `main` of its own, is
  too long or is not text is refused, with the compiler's words where there are any.
- A compile waits while the machine is taken, and no more than the set number of built bots is kept.
- **Each part was taken out on purpose.** Of ten breaks eight made a test fail. The two that did not are second
  layers: without the limit by the clock, the limit on processor time still stops an endless compile; and a cap
  on the compile as a whole, which was removed for that reason (Limits).

**A league match on the Jetson:** 20 seconds, three example bots, fenced, on cores 1 to 3, the watcher on core 0
and the matcher on core 4. The match replays, the feed is whole, the house bots kept up and the engine was never
behind.

| seat | messages in the match | in its busiest second | still waiting at the end |
|---|---|---|---|
| house market maker | 91,972 | 4,906 | 0 |
| each of the five house traders | 9,268 to 10,068 | 507 to 526 | 0 |
| each example bot (4 messages a tick) | 79,998 | 4,054 | 0 |

- **So a cap of 10,000 leaves the house market maker twice the room it used.**
- The log of that match is 45 MB.

**The league, from the website** (`arena/tests/test_l2a_league.py`, 35 checks; run with the website on the Mac
and the matches on the Jetson over `ssh`, and with both on the Mac without a fence):

- A C++ bot is uploaded and compiled; one that does not compile is rejected with the compiler's words.
- A round plays a match: house bots and the players' bots, rated on the L2a board only. The Python leagues do
  not seat C++ bots, nor the other way round, and a player has one of each kind competing.
- The website learns the seed with the result.
- A match with a bot that no longer compiles, one in which the engine fell behind, and one played without the
  fence where the fence was asked for: each is stored as not played and rates nobody.
- A bot that leaves at its first tick is played around and its seat says "ended with code 7". On the Jetson a bot
  that opens a file "was stopped by the fence". The bot next to them has nothing against its name.
- **Each rule was taken out on purpose: 11 of 11 made a check fail** (one of them, the website dropping the
  fence without being asked, only with the matches on the Jetson: a Mac has no fence to drop).

**Everything else still passes:** the engine's tests (127 on the Mac; 128 on the Jetson, where the list of
system calls is pinned too) and the compile-and-match tests, in the normal build and under the thread, address
and undefined-behaviour checkers; all twelve arena test files on the Mac. Both golden hashes are unchanged. The
race on the Jetson is as it was, fenced or not (median 1.60 to 1.70 µs from tick to order), and so is the
market demo (the middle of the book 39 ticks from the hidden price).

**Not run by me:** the arena tests on Python 3.10 (the CI job does), and a deployed website (none exists).

## What a player does

1. Writes one file with `class Bot : public tp::L2aBot` (the upload page shows the example).
2. Uploads it as a C++ bot. If it does not compile, the page shows what the compiler said.
3. Presses Compete. It plays in the next L2a round, against the house bots and the other players' bots.

The bot is one thread, has no files and no network, and what it prints goes nowhere. It may sleep.

## Limits

- **The compile's fence is what it can see and its limits; no list of system calls.** See Rejected.
- **The compile's limits are per process and by the clock. There is no cap on the compile as a whole.** One was
  built (the user's cgroup, through `systemd-run`) and taken out again: with it removed no test failed, and I
  could not name a source file it would stop that the other limits do not. A source file cannot start programs.
- **Built bots are never deleted.** One small program per version of a bot.
- **Running a round keeps the web request open** for as long as its matches take, as in the other leagues: 20
  seconds a match here.
- **One machine, one match at a time.** A league with many players needs more of them.
- **A bot that dies leaves its orders in the book,** and there is no cancel-all ([TODO.md](../TODO.md)).
- **The cores are not isolated and the clocks not locked.** That needs the owner at the Jetson
  ([TODO.md](../TODO.md), item 2). The league pins; it cannot keep the system off those cores.
- **The message cap is one number for every seat.** If it ever binds the house market maker, old quotes of its
  stay in the book; the result shows it.

## Reviewed

An independent review, Dec 26, with the Jetson to itself and the task of breaking the fence, the compile and
the league as a hostile player would: by handing in source code. It could not get the seed or the price out,
and nothing it tried left the fence.

| what it found | what was done |
|---|---|
| **A bot that sent as fast as it could wrecked the match for everyone, cap or no cap.** Each message over the cap was still taken, queued and answered with a refusal: 25 million of them in 5 seconds. The engine fell behind 33,000 times, the house bots could not keep up, and an honest neighbour went from +9,000 to −319,000. The match was rated all the same. | D-G6: what is over the rate is not read. The reviewer's own flooding bot, run again: the engine never behind, the house bots kept up, the neighbour at +94,000 to +102,000, which is what it earns next to a bot that keeps exactly to the cap. And D-G12: a match in which the engine fell behind rates nobody. |
| **Compiles did not wait for matches, or for each other,** so uploads could disturb a match being played; and built bots piled up for ever. | D-G7, D-G4. |
| **The compiler could read all of `/usr`,** and the text of a file comes back in the compiler's error. Nothing secret was there on the Jetson. | D-G2: only the compiler's own folders. |
| The fence's tests try some system calls; a call added to the list by mistake would not be noticed. | The list is written out a second time in a test, and has to match. |

Tried, and stopped (each seen on the Jetson):

- **To learn the seed:** a bot holds handles 0 to 4 and nothing else; the feed is exactly the feed and its own
  region exactly its two ring buffers; the match program's arguments do not have it; its environment and its
  memory are refused to another program of the same user; the log is empty until the match is over.
- **System calls that end the bot:** opening a file, `memfd_create`, `io_uring_setup`, `userfaultfd`, `keyctl`,
  `ptrace`, `pwrite64`, a new user namespace.
- **Starting itself again** (allowed, because that is how a bot is started): it is the same program under the
  same list on the same core, and is stopped when the match ends.
- **Overwriting its own region on every tick:** 24 million impossible counters counted, the match and the
  neighbour unharmed.
- **Staying after the match, or outliving a match program that was killed:** stopped within seconds, nothing
  left running.
- **From a source file:** `/etc/passwd`, `/proc/self/maps`, the home folder, another player's source or program:
  not there.
- **The website:** the compiler's words are shown as text, not as a page.

Not looked at by the review: bugs in the kernel or in bubblewrap, CPU faults of the Spectre kind, the exact time
from tick to order under a flood (it went by whether the house bots kept up), and the arena's tests (read, not
run). The review of step 1 is in [the fence design](l2a-fence-design.md).
