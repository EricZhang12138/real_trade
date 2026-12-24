# TODO — the only live list

Dec 22, 2026. Everything engine-side is built and green: all four execution tiers (L0, L1-metered, L2a, L2b),
the arena with per-tier leagues, and tamper-resistant metering. **These are the only four open items.**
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
- **L2a has no protection against a cheating bot.** All bots run as one user, so one bot can open another's ring
  buffers or overwrite the market data. It could also read a house bot's memory, where the match seed is, and
  the seed gives away the hidden price. Before outside code runs there: a user account per bot, and read-only
  market data.
- **Start the house bots as programs of their own.** They exist ([design](docs/l2-house-bots-design.md)): market
  maker, noise traders and informed traders that join an L2 match like players. `l2_market` runs them as threads
  of one program; a league needs to start them next to the players' programs.
- **Session reconnect/resume** — players can only join before the match starts, so a client that drops mid-match
  cannot rejoin (it is cleanly *refused*, not resumed; a regression test pins that everyone else is unaffected). Real players will disconnect;
  resume-vs-restart + MD resync is a protocol decision that shapes with the submission model.
- L2b legal/safety stance: remote connections revisit the PRD's isolation + legal position.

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
- [ ] **Security review** of the isolation (PRD gate). Include: the metering redundancy audit backstop
      (re-run sampled `l1m` matches, require identical tape hashes — covers the ctypes-level residual that
      remains after the frame-walk fix), and the L2b deploy posture (TLS, kill-switch, DDoS).
- [ ] **Match seeds stay secret until the match is over.** Whoever has a seed can compute the hidden price
      ([design](docs/hidden-price-design.md), D-P10). The sandbox no longer gets it and the web app draws seeds at
      random; check that the deploy's logs, queue and admin pages don't show the seed of a match still running.
- [ ] **Three gaps an independent review found (Dec 24), all older than the hidden-price change:**
      a strategy can swap `sys.stdout` or `json.dumps` at import time, before the sandbox host uses them, and so
      forge its metered cost; `Side` is an enum in the kit but a plain number in the sandbox, so code such as
      `fill.side.value` works locally and fails in the arena (`== Side.BUY` works in both); and when a strategy
      raises during a match, the step is skipped and nothing records why.
- [ ] **Abuse controls**: rate-limit the untrusted-code endpoints (`/upload`, `/backtest`) and cap body
      size — currently unbounded per-IP. (CSRF is partly blunted by `SameSite`, but a token is still TODO.)
- [ ] Email provider + **magic-link** sign-up with a verified identity (replace the spoofable dev
      email-only auth); Postgres as the prod DB.
- [ ] **Targets** set for activation / retention / ranking quality / reliability, and instrumented.
- [ ] Legal sign-off on "game, not gambling / adults-only / minimal data" positioning (record consent,
      not just an unchecked box).

## 4 · Reset ratings after the two market changes (needs the owner's OK)

Both built Dec 24, 2026:

- **L1 wake-ups** ([design + results](docs/l1-event-wakeups-design.md)): `on_trade` / `on_fill` / `on_reject`, and
  noise orders spread across the tick. The L1 market changed.
- **Nobody is told the price** ([design + results](docs/hidden-price-design.md)): no signal, a price that wanders,
  informed house traders. Both markets changed, and a stored strategy that reads `obs.signal` now does nothing in a
  match (uploading one again is refused, with the reason).

What remains: reset `l0` and `l1m` ratings wherever they exist, and re-upload strategies written for the new rules.
Old and new results aren't comparable. The L2b race across the network has not been re-run since (L2a on the Jetson
has: unchanged).

---

**Testing/CI gaps worth closing (not deploy-gating):** no Jetson/aarch64 leg in CI (determinism's ARM
gate is manual — a QEMU-user golden run would automate it); the cross-*process* shm ring is only
exercised in `bench_ring`, never under `ctest`/TSan.

---

**Parked on purpose (ideas, not to-dos):** `on_timer` wakeups;
continuous event-driven house bots (old Phase X); per-opcode cost tables and cross-version bytecode
normalization (uniform costing stands until demonstrably gamed); a C-accelerated tracer; per-league seasons /
promotion-relegation; prebuilt kit wheels; immediate-or-cancel orders for players (the match core has them). If one becomes real work, it moves up into the list above.
