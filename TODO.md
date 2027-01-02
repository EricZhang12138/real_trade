# TODO — the only live list

Dec 26, 2026. Everything engine-side is built and green: all four execution tiers (L0, L1-metered, L2a, L2b),
the arena with leagues for L0, L1-metered and L2a, three data levels in each tier, and metering that is hardened but not proven
(see the owner decision in item 3). **These are the only three open items.**
Anything previously marked "open/deferred" in other docs is folded in here, done, or deliberately parked (see
the end). Design docs point here instead of keeping their own lists.

**Only the real-time modes (L2a, L2b) are kept; L0 and L1 are being taken out.** The owner agreed on Jan 2, 2027
to the plan in [real-time-only-design.md](docs/real-time-only-design.md). It goes in steps, one pull request
each. Done: `main` is tagged `four-tiers`, and real time has pinned fingerprints (steps 0 and 1). Nothing is
removed yet. The next step makes the website real time only. The last step rewrites this list, so nothing below
about L0, L1, the Python kit, the sandbox or the meter is worth starting.

---

## 1 · L2a / L2b as arena leagues

Make the real-time tiers playable competitions, like `l0`/`l1m` already are.

**L2a is a league on the website since Dec 26, 2026.** Built and tested, deployed nowhere. Players hand in C++
source; it is compiled and run inside a fence on the machine with the cores; the arena plays rated matches there
and stores the result, the log and the ratings. Two independent reviews tried to break it and what they found is
fixed. How it works and what was measured: [l2a-fence-design.md](docs/l2a-fence-design.md) (the engine and the
fence), [l2a-league-design.md](docs/l2a-league-design.md) (the compile and the league); the brief it started
from: [l2a-league-handoff.md](docs/l2a-league-handoff.md). L2b is not a league yet.

What is left for L2a:

- **The owner's decisions:**
  - **Who may upload a C++ bot.** Asked on Dec 26, not answered: may people the owner invites play now, or
    nobody until the owner has read the two reviews? Opening it to everyone also needs the limits on uploads in
    item 3: every upload is a compile on the L2a machine.
  - **The message cap and the length of a match.** Today 10,000 messages a second for every seat (twice what the
    house market maker used) and 20 seconds (`TP_L2A_MAX_MSGS_PER_SEC`, `TP_L2A_TICKS`).
  - **What happens to a seat that tampered with its ring buffer or flooded.** Today it is shown on the match
    page and changes nothing else.
  - **Cap the house market maker's unanswered quotes?** When its answers are many ticks late it quotes again
    every 4 ticks, without a cap: up to 154 orders resting, seen only under the thread checker with heavy load
    ([design](docs/l2-house-bots-design.md), Limits). A cap bounds what is in the book but stops it quoting
    while it waits.
- **Give the league a home.** The prototype runs from a scratch folder on the Jetson. A league needs the engine
  installed there for good, the cores of item 2, and in time more than one machine: it plays one match at a time.
- **A long match needs a feed that does not keep everything.** The feed is one log for the whole match: at a cap
  of 10,000 a 20-second match of nine seats needs 380 MB for it, and its log is 45 MB. Thirty minutes is out of
  reach as built.
- **A bot that dies leaves its orders in the book.** Needs a cancel-all, and cancelling a seat's orders when its
  program ends. With them: cancel acks. (Cancel-all matters to our own market maker too: if answers to its
  orders are lost, it cannot find those orders again. See [l2-house-bots-design.md](docs/l2-house-bots-design.md),
  Limits.)
- **Two things about timing that were not measured:** a bot that keeps writing to its own ring buffer's counters
  to slow the watcher's look at it ([fence design](docs/l2a-fence-design.md), Limits), and whether the time an
  unseen order takes can be read from a live match (below).
- **The house bots stay threads of the match program** ([fence design](docs/l2a-fence-design.md), D-F16). An
  earlier entry here asked for programs of their own; the fence made that unnecessary.

For L2b, and for both:

- Scheduler/worker integration for L2b, and its legal and safety stance (remote connections revisit the PRD's
  isolation and legal position).
- UDP/multicast market data.
- **Count what the system holds for a slow player.** In L2b, "1 MB behind" starts counting only after the system's
  own buffers are full: about 1.2 MB more on Linux ([measured](docs/l2b-gateway-design.md), Limits). To count it,
  ask the system how much is still unsent, or set the buffer size ourselves. It changes when a real player is cut
  off, so decide it with the league's rules.
- **Session reconnect/resume** — players can only join before the match starts, so a client that drops mid-match
  cannot rejoin (it is cleanly *refused*, not resumed; a regression test pins that everyone else is unaffected). Real players will disconnect;
  resume-vs-restart + MD resync is a protocol decision.
  From data level 2 the feed is the book's *changes* ([design](docs/data-levels-design.md)), so a player who comes
  back needs the whole book sent once before it can follow them again.
- **L2b's message cap was chosen before orders reached the feed.** Its default (100,000 a second) sends every
  player megabytes a second at data level 2, and the slowest is cut off. L2b refuses what is over the cap,
  message by message; in L2a that let a flood put the whole match behind
  ([league design](docs/l2a-league-design.md), Reviewed). Not tried against L2b.
- **Repeat the L2b measurement across the network at data level 2.** It was taken on the old feed, the best bid
  and ask only; the fuller feed carries about four and a half times the records. The L2a race is the same at every level on the
  Jetson and on the Mac ([results](docs/data-levels-design.md)). `l2a_race` and `l2b_race` take `--data-level`.
- **Can the time an unseen order takes be read from a live match?** The numbers on orders and trades no longer
  show an order that neither trades nor rests ([design](docs/order-numbers-design.md)), but in L2 it still holds
  the matching thread for 0.1 to 0.3 µs. Not measured as an attack. Try it before an L2 league has informed traders
  worth finding.

## 2 · L2a D5 isolation hardening (needs the operator at the Jetson — sudo)

Acceptance already passed un-hardened; this is jitter quality (t2t p99 ~8 µs today vs p50 832 ns).

- `sudo jetson_clocks` (+ `nvpmodel` max): lock CPU frequency — also removes per-core DVFS as a fairness
  wrinkle.
- cgroup-v2 isolated cpuset for cores 0–3 (`cpuset.cpus.partition=isolated`); keep OS on cores 4–5.
- Move IRQ affinity off cluster 0.
- Later / reboot-gated: `isolcpus nohz_full rcu_nocbs` boot args via `/boot/extlinux/extlinux.conf`.
- Re-run `l2a_race` + `bench_ring`; record the hardened jitter numbers.
- The watcher split is validated on the Jetson ([results](docs/l2a-watcher-design.md)); use `--cores 0,1,2,3,4`. It showed
  that core 3 reacts slightly sooner than core 2 (~55/45 between equal bots). Re-check once clocks are locked, and
  rotate players between cores in any league.

- L2b network numbers were taken over the USB cable, whose driver holds packets ~300 µs
  ([analysis](docs/l2b-gateway-design.md)). Repeat them over Ethernet.

## 3 · Open-beta deploy checklist (M4 remainder — product/ops/legal, not code)

Code groundwork landed in the Dec-2026 audit remediation: `TP_ENV=prod` now **fails closed** when the
session secret is a dev default or the sandbox isn't gVisor (`config.check_prod_config`); the session key
is env-sourced (`TP_SESSION_SECRET`), `/admin/run-round` is auth-gated (`TP_ADMIN_EMAILS` in prod),
cookies are `SameSite=lax`/`Secure`-in-prod; additive DB migrations run on startup; a tripped-meter
forfeit is now persisted (`Participant.cheat`). The **D-C5 metering bypass** (exception-traceback frame
walk + the missed `sys.monitoring` mutators) is closed and regression-tested on both meter paths. What
remains is genuinely product/ops/legal:

- [ ] Linux hosting running the **gVisor** sandbox (`TP_SANDBOX=gvisor`; guard fails closed, and prod now
      refuses to boot on the subprocess sandbox). Add a web container / ASGI server / TLS + reverse proxy
      (none exist yet; `docker-compose.yml` is Postgres-only).
- [ ] **Owner decision: measure the metered league from outside the interpreter?** Today the meter sits in the
      same Python process as the strategy, and what keeps a strategy away from it is a check on the source text
      ([design](docs/sandbox-metering-design.md)). On Dec 24 five ways around that check were found in one day.
      All are closed, but a text filter cannot be shown to be complete. The sound fix is to run the strategy's
      Python inside something that counts for us (WebAssembly, for one): nothing the strategy does can change
      that count, and built-ins get billed for what they really do (today `sum()` over 2,000 numbers is billed
      72 times less than the same loop). Until then, do not put anything of value on the `l1m` board.
- [ ] **Security review** of the isolation (PRD gate). Include the upload check and the six tricks that still
      work at run time without it ([design](docs/sandbox-metering-design.md)), and the L2b deploy posture (TLS,
      kill-switch, DDoS). Re-running sampled `l1m` matches does not catch a strategy that cheats the same way
      twice.
- [ ] **Build the sandbox image with the same Python as the web app, 3.12 or newer.** A sandbox on another
      Python is now refused when it starts, so a mismatch shows up as every match failing, not as a quiet gap.
      Not yet run under gVisor.
- [ ] **Match seeds stay secret until the match is over.** Whoever has a seed can compute the hidden price
      ([design](docs/hidden-price-design.md), D-P10). The sandbox no longer gets it and the web app draws seeds at
      random; check that the deploy's logs, queue and admin pages don't show the seed of a match still running.
- [ ] **Abuse controls**: rate-limit the untrusted-code endpoints (`/upload`, `/backtest`) and cap body
      size — currently unbounded per-IP. With the L2a league an upload of a C++ bot is a compile of up to a
      minute on the L2a machine, and compiles wait their turn with matches: a stream of uploads holds up the
      league. (CSRF is partly blunted by `SameSite`, but a token is still TODO.)
- [ ] Email provider + **magic-link** sign-up with a verified identity (replace the spoofable dev
      email-only auth); Postgres as the prod DB.
- [ ] **Targets** set for activation / retention / ranking quality / reliability, and instrumented.
- [ ] Legal sign-off on "game, not gambling / adults-only / minimal data" positioning (record consent,
      not just an unchecked box).
- [ ] **Changing a league's data level is a new season.** Strategies accepted at the old level may raise at the
      new one, and the ratings were earned on another view of the book. Today the arena tries a strategy again
      only when it is put in to compete, and the board only says that its matches were played at more than one
      level. Still to build if levels are ever changed on a running arena: re-check every stored strategy, and
      start the board again ([design](docs/data-levels-design.md), Not included). The same goes for any change
      to what a strategy is shown: since Dec 25 order ids are large scrambled numbers, and a stored strategy that
      took one for a small number raises on every step ([design](docs/order-numbers-design.md), Not included).

---

**Not re-run since the price was hidden (Dec 24):** the L2b race across the network (L2a on the Jetson has been:
unchanged).

**Testing/CI gaps worth closing (not deploy-gating):** since Jan 2, 2027 CI runs on ARM (GitHub's Linux ARM
machine), with the plain engine tests once more on x86, so the pinned hashes are checked on both chips on every
pull request. Still by hand on the Jetson before a merge: the fence, pinned cores, the Jetson's own compiler
(gcc 11) and the address checkers on ARM (in CI they run on x86); the cross-*process* shm ring is only
exercised in `bench_ring`, never under `ctest`/TSan. `obs.bids` and `obs.asks` are one list in the sandbox and a
fresh copy on every read in the kit, so a strategy that sorts one in place plays differently in the two (the new
order lists are tuples for that reason; changing these two changes what the metered league bills).

**Left open by the review of the pinned real-time tests (Jan 2, 2027; [real-time-only-design.md](docs/real-time-only-design.md), Checked):**
- `round_div` rounding a tie up instead of to even is noticed by no test. Only fees and the pull to `mu` use it,
  and both are off today. (Taking the position-limit clamp out of `clamp_config` is noticed by nothing either,
  but by reading it changes nothing for any limit up to 1e12.)
- The pinned state of the core after the 20,000-message stream (`test_fuzz.cpp`) was never the only test to
  notice a break, in 61 tries. A third of its messages name a seat that does not exist, and 2 of its 3,294
  cancels remove an order.
- Breaks were tried on the core, the book, the log, the replay and the result. Of the live half of a match only
  the door, the price a move tells the core, the size at a price on the feed and a trade's side and ids were
  tried: the watcher, the answers and the rest of the feed were not.

**A real-time test line that a slow machine fails (seen Jan 1, 2027 on GitHub's macOS runner):** the L2b
house-bots test (`engine/tests/test_l2b.cpp`) allows 1 house order in 10 to arrive a step late, and 264 of about
1,240 did. It judges that line whenever the bots *sent* in time (88 of 1,332 were dropped as late, under its 1 in
10), but an order sent in time can still arrive late over TCP on a busy machine. Test only: the 126 other engine
tests passed there, and all 127 pass on the Mac. Not yet reproduced on the Jetson. The next push of the same code
passed on that runner, which points at timing. That runner is out of CI since Jan 2, 2027; the line is still
weak and can fail again on another slow machine.

**Two more such lines (seen Jan 2, 2027 on GitHub's ARM machine, under the address checkers):** both house-bots
tests (`test_l2a.cpp`, `test_l2b.cpp`) check that the house market maker never has more than three ladders of
orders resting, and they judge that line even when they say the machine was too busy to judge the timing. There
the test program took 305 s (17.5 s on GitHub's x86 machine, 141 s on the Jetson), the house traders dropped
1,786 of 1,789 orders as late, and the market maker had 228 orders resting. No memory fault was reported. CI
runs the address checkers on x86 for that reason. It is the open question above, "Cap the house market maker's
unanswered quotes?", seen from the tests' side.

**The fence in CI (looked at on Jan 2, 2027, not done):** neither of GitHub's machines can make the fence as it
comes, so the six fence tests and the fence lines of the engine tests are skipped there.
- The ARM machine (Ubuntu 24.04) has no bubblewrap installed, and it restricts user namespaces
  (`kernel.apparmor_restrict_unprivileged_userns = 1`).
- The x86 machine (Ubuntu 26.04) has bubblewrap, and a plain `bwrap --unshare-all` works there, but
  `l2a_host.py fence` still says no. Probably its view of the compiler leaves out `/usr/lib64`, where x86 Linux
  keeps its program loader (from reading `_toolchain_view`; not tried). The x86 fence has never run anywhere.
- The list of system calls a fenced bot may make was found with the Jetson's C library. A newer one may need
  more.

---

**Parked on purpose (ideas, not to-dos):** `on_timer` wakeups;
continuous event-driven house bots (old Phase X); per-opcode cost tables and cross-version bytecode
normalization (uniform costing stands until demonstrably gamed); a C-accelerated tracer; per-league seasons /
promotion-relegation; prebuilt kit wheels; immediate-or-cancel orders for players (the match core has them);
each player choosing its own data level (richer data against speed); a wake-up for Python strategies when the
book changes; the best bid and ask sent at every change at data level 1, not only at ticks. If one becomes real work, it moves up into the list above.
