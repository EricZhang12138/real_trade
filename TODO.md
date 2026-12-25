# TODO — the only live list

Dec 25, 2026. Everything engine-side is built and green: all four execution tiers (L0, L1-metered, L2a, L2b),
the arena with per-tier leagues, three data levels in each tier, and metering that is hardened but not proven
(see the owner decision in item 3). **These are the only four open items.** Item 4 is new and is a leak: read
it first.
Anything previously marked "open/deferred" in other docs is folded in here, done, or deliberately parked (see
the end). Design docs point here instead of keeping their own lists.

---

## 1 · L2a / L2b as arena leagues

Make the real-time tiers playable competitions, like `l0`/`l1m` already are.

**Gated on an owner decision — the L2 submission model** (tiers design §12): do players *upload source* (we
compile on a trusted toolchain — safer, enables review) or *connect a pre-built binary / remote client*
(more real, larger attack surface)? Everything below shapes around that choice.

- Provision the league host (the Jetson is the prototype; a league needs a pool of isolated-core boxes).
- Scheduler/worker integration: run L2a/L2b matches, store tapes as the match log, per-league ratings
  (the league plumbing from `arena-leagues-design.md` is ready for new league ids).
- Protocol gaps accepted in Phase D/E, needed for real players: cancel acks, a cancel-all message, UDP/multicast
  market data, cancelling a player's resting orders when they disconnect. (Cancel-all matters to our own market
  maker too: if answers to its orders are lost, it cannot find those orders again. See
  [l2-house-bots-design.md](docs/l2-house-bots-design.md), Limits.)
- **Count what the system holds for a slow player.** In L2b, "1 MB behind" starts counting only after the system's
  own buffers are full: about 1.2 MB more on Linux ([measured](docs/l2b-gateway-design.md), Limits). To count it,
  ask the system how much is still unsent, or set the buffer size ourselves. It changes when a real player is cut
  off, so decide it with the league's rules.
- **L2a has no protection against a cheating bot.** All bots run as one user, so one bot can open another's ring
  buffers or overwrite the market data. It could also read a house bot's memory, where the match seed is, and
  the seed gives away the hidden price. Before outside code runs there: a user account per bot, and read-only
  market data.
- **Start the house bots as programs of their own.** They exist ([design](docs/l2-house-bots-design.md)): market
  maker, noise traders and informed traders that join an L2 match like players. `l2_market` runs them as threads
  of one program; a league needs to start them next to the players' programs.
- **Cap the house market maker's unanswered quotes?** When its answers are many ticks late it quotes again every
  4 ticks, without a cap: up to 154 orders resting, seen only under the thread checker with heavy load
  ([design](docs/l2-house-bots-design.md), Limits). A cap bounds what is in the book but stops it quoting while
  it waits. Decide with the league's rules.
- **Session reconnect/resume** — players can only join before the match starts, so a client that drops mid-match
  cannot rejoin (it is cleanly *refused*, not resumed; a regression test pins that everyone else is unaffected). Real players will disconnect;
  resume-vs-restart + MD resync is a protocol decision that shapes with the submission model.
  From data level 2 the feed is the book's *changes* ([design](docs/data-levels-design.md)), so a player who comes
  back needs the whole book sent once before it can follow them again.
- **Set a message cap for every L2 league, and size the feed from it.** From data level 2 every order and cancel
  that is applied is on the feed. In L2a the feed is one log for the whole match, and without a cap one bot can
  fill it for everyone, on purpose or by requoting on every change it causes itself. `L2aConfig::max_msgs_per_sec`
  refuses the excess, and with it the engine checks before the match that the log is big enough; it is off by
  default ([design](docs/data-levels-design.md), D-V11). Pick the number per league: the house market maker alone
  replaces six quotes (twelve messages) whenever it trades, and it does not send a refused cancel again, so a cap
  that binds it leaves its old quotes in the book. L2b has had a cap all along, but its default (100,000 a second) was chosen when
  orders did not reach the feed: at that rate every player is sent megabytes a second, and the slowest is cut off.
- **Repeat the L2b measurement across the network at data level 2.** It was taken on the old feed, the best bid
  and ask only; the fuller feed carries about four and a half times the records. The L2a race is the same at every level on the
  Jetson and on the Mac ([results](docs/data-levels-design.md)). `l2a_race` and `l2b_race` take `--data-level`.
- L2b legal/safety stance: remote connections revisit the PRD's isolation + legal position.

- **In an L2 league, comparing order ids must not be how a bot finds its place in a queue,** if item 4 is fixed
  the way it proposes: `L2Book::ahead_of` then has to go by the order the records arrive in.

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
      size — currently unbounded per-IP. (CSRF is partly blunted by `SameSite`, but a token is still TODO.)
- [ ] Email provider + **magic-link** sign-up with a verified identity (replace the spoofable dev
      email-only auth); Postgres as the prod DB.
- [ ] **Targets** set for activation / retention / ranking quality / reliability, and instrumented.
- [ ] Legal sign-off on "game, not gambling / adults-only / minimal data" positioning (record consent,
      not just an unchecked box).

- [ ] **Changing a league's data level is a new season.** Strategies accepted at the old level may raise at the
      new one, and the ratings were earned on another view of the book. Today the arena tries a strategy again
      only when it is put in to compete, and the board only says that its matches were played at more than one
      level. Still to build if levels are ever changed on a running arena: re-check every stored strategy, and
      start the board again ([design](docs/data-levels-design.md), Not included).

## 4 · Order numbers give away the informed traders

Found Dec 25 by the two independent reviews of the data levels. **It is on `main`, in every tier; data levels
did not cause it.** It breaks the rule that nobody is told the price ([design](docs/hidden-price-design.md)):
informed orders are supposed to look like noise.

- **How.** The match core numbers accepted orders and trades with one counter, and players see those numbers:
  every trade's `.seq`, and the ids of their own orders. An order that is accepted but neither trades nor rests
  leaves a hole in the numbers. Almost only one kind of order does that: an informed trader's, when someone else
  took the mispriced quote first.
- **Measured** (L1, 2,000 ticks, the house bots and one player who only watches, data level 2): 202 such orders
  counted from the holes between trade numbers, of which 200 were informed traders'. A second seed: 198 of 198.
  Each one says the best quote was at least 10 ticks from the hidden price at that moment.
- **Where.** L0 and L1 at every data level, through `.seq`. In L2 trades carry no number, but a player's own
  order ids sample the same counter, and at data level 3 every resting order's id is on the feed.
- **Proposed fix** (changes what players see; the match, the log and the golden hashes stay as they are):
  1. the number players see on a trade counts trades only;
  2. the order ids players see are scrambled for each match, one to one, and turned back at the edge of the
     engine, so the core and the log keep the real ones;
  3. at data level 3 the queue order then comes from the order of the list or of the records, not from comparing
     ids.
- **Owner's call.** Until it is decided, do not run a league at data level 3 for anything that matters.

---

**Not re-run since the price was hidden (Dec 24):** the L2b race across the network (L2a on the Jetson has been:
unchanged).

**Testing/CI gaps worth closing (not deploy-gating):** no Jetson/aarch64 leg in CI (determinism's ARM
gate is manual — a QEMU-user golden run would automate it); the cross-*process* shm ring is only
exercised in `bench_ring`, never under `ctest`/TSan. `obs.bids` and `obs.asks` are one list in the sandbox and a
fresh copy on every read in the kit, so a strategy that sorts one in place plays differently in the two (the new
order lists are tuples for that reason; changing these two changes what the metered league bills).

---

**Parked on purpose (ideas, not to-dos):** `on_timer` wakeups;
continuous event-driven house bots (old Phase X); per-opcode cost tables and cross-version bytecode
normalization (uniform costing stands until demonstrably gamed); a C-accelerated tracer; per-league seasons /
promotion-relegation; prebuilt kit wheels; immediate-or-cancel orders for players (the match core has them);
each player choosing its own data level (richer data against speed); a wake-up for Python strategies when the
book changes; the best bid and ask sent at every change at data level 1, not only at ticks. If one becomes real work, it moves up into the list above.
