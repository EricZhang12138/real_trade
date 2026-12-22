# TODO — the only live list

Dec 22, 2026. Everything engine-side is built and green: all four execution tiers (L0, L1-metered, L2a, L2b),
the arena with per-tier leagues, and tamper-resistant metering. **These are the only three open items.**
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
- Protocol gaps accepted in Phase D/E, needed for real players: cancel acks, private-signal MD,
  gateway ingress timestamps, UDP/multicast market data.
- L2b legal/safety stance: remote connections revisit the PRD's isolation + legal position.

## 2 · L2a D5 isolation hardening (needs the operator at the Jetson — sudo)

Acceptance already passed un-hardened; this is jitter quality (t2t p99 ~8 µs today vs p50 832 ns).

- `sudo jetson_clocks` (+ `nvpmodel` max): lock CPU frequency — also removes per-core DVFS as a fairness
  wrinkle.
- cgroup-v2 isolated cpuset for cores 0–3 (`cpuset.cpus.partition=isolated`); keep OS on cores 4–5.
- Move IRQ affinity off cluster 0.
- Later / reboot-gated: `isolcpus nohz_full rcu_nocbs` boot args via `/boot/extlinux/extlinux.conf`.
- Re-run `l2a_race` + `bench_ring`; record the hardened jitter numbers.

## 3 · Open-beta deploy checklist (M4 remainder — product/ops/legal, not code)

- [ ] Linux hosting running the **gVisor** sandbox (`TP_SANDBOX=gvisor`; guard already fails closed).
- [ ] **Security review** of the isolation (PRD gate). Include: the metering redundancy audit backstop
      (re-run sampled `l1m` matches, require identical tape hashes — covers the documented ctypes-level
      residual), and the L2b deploy posture (TLS, kill-switch, DDoS).
- [ ] Email provider + **magic-link** sign-up (replace dev email-only auth); Postgres as the prod DB.
- [ ] **Targets** set for activation / retention / ranking quality / reliability, and instrumented.
- [ ] Legal sign-off on "game, not gambling / adults-only / minimal data" positioning.

---

**Parked on purpose (ideas, not to-dos):** continuous Poisson noise arrivals; `on_trade`/`on_timer` wakeups;
continuous event-driven house bots (old Phase X); per-opcode cost tables and cross-version bytecode
normalization (uniform costing stands until demonstrably gamed); a C-accelerated tracer; per-league seasons /
promotion-relegation; prebuilt kit wheels. If one becomes real work, it moves up into the list above.
