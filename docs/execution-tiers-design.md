# Execution Tiers — Design Spec

Dec 20, 2026 · Draft for sign-off

Supersedes the single step-loop execution model in [core-simulator-design.md](core-simulator-design.md) §5
and promotes **low-latency** from a PRD non-goal to a first-class product axis. The matching rules (§4),
market model (§6), determinism arithmetic (§2) and canonical log of that spec **carry over unchanged** — this
spec changes only *how time advances* and *how a participant reaches the matcher*. **[D#]** = §12.

> **Dec 24, 2026: nobody is told the price, in any tier** ([hidden-price-design.md](hidden-price-design.md)). Where
> this spec says "signal" or a "signal tick", read: a tick with the top of the book. The fair price is never on a feed.

> **Dec 25, 2026: how much of the book players see is a match setting, in every tier**
> ([data-levels-design.md](data-levels-design.md)): the best bid and ask, every price, or every order. From level 2
> the L2 feed also carries each change to the book.

## 1. Goal — one engine, four tiers

Four tiers of play on one shared core, selectable per match, from today's fair/reproducible/Python game up
to a real wall-clock, co-located, bring-your-own-hardware race. A strategy targets one tier; tiers are
**separate leagues** (P&L isn't comparable across different physics).

| Tier | Engine's role | Clock | Strategy runs on | "Fast" means | Reproducible | Fair | Python | Realism |
|---|---|---|---|---|---|---|---|---|
| **L0 Round** *(today)* | polls your code each step | virtual, lock-step | in-proc / piped | — (shuffle neutralizes it) | ✅ seed | ✅ | ✅ | low |
| **L1 Modeled** | calls & **meters** your code | virtual, event-driven | your CPU | less compute (deterministic cost) | ✅ seed | ✅ | ✅ | medium |
| **L2a Real / you host** | receives messages | real wall-clock | your box, 1 isolated core each | real tick-to-trade, equal HW | ❌ tape-replay | ✅ HW-equalized | ❌ C++/Rust | high |
| **L2b Real / they host** | receives messages | real wall-clock | their box, over the network | real tick-to-trade, their HW | ❌ tape-replay | ❌ HW is the edge | ❌ C++/Rust | max |

## 2. The unifying idea

A matching engine is a **pure function of an ordered, timestamped message stream** (orders/cancels) plus the
seeded market process. Real exchanges are deterministic *given the sequence they received* — the only
non-determinism is *when* each message arrives. So all four tiers share one core and one tape; they differ
only in **what assigns timestamps** (the clock) and **how messages travel** (the transport).

```
[ Match core ]   book + price-time match + fees + market + settlement + tape     (shared · exists today)
     ▲ apply(ts, seq, msg)            ▼ emit md-event
[ Sequencer ]    assigns authoritative (ts, seq); feeds core in order; publishes the MD feed   (shared)
     ▲ inbound msgs                   ▼ market-data feed
[ Driver ]       L0 lock-step · L1 virtual-time+meter · L2a shm/isolated-core · L2b network gateway  (per tier)
     ▲▼
[ Participant ]  Python event SDK (L0/L1)  ·  C++/Rust client (L2)
```

**Reused as-is / lightly adapted:** `book.cpp` matching, `engine.cpp::submit` (price-time + the maker/taker
fees we just wired), `market.hpp` (continuous-ized), `log.cpp` → the tape, `config`, `scoring`, the arena, the
sandbox isolation machinery.
**Replaced:** `engine.cpp::step_once` loop + the Fisher-Yates shuffle (`engine.cpp:145`) → Sequencer + drivers;
the synchronous `act(obs)` + per-step pipe RPC (`sandbox.py`) → async event SDK + binary transport; the
per-step signal → a latency-bearing market-data feed.

## 3. L0 — Round-based (keep)

Today's model re-expressed on the shared core: every message in a step gets the same virtual `ts`; ties broken
by the `match:shuffle` stream, so speed *cannot* matter — by design. No code-visible change to strategies; the
existing `on_step` API and the parity/golden hashes stay green. L0 is the "learn the game" tier.

## 4. L1 — Modeled latency (deterministic)

- **Virtual-time event queue** keyed `(ts, seq)`. Market-data events (book delta / trade / signal tick) wake
  subscribed participants; a participant's emitted orders arrive at `wake_ts + cost`. The matcher processes in
  `(ts, seq)` order — **arrival order replaces the shuffle**, so reacting earlier wins queue priority and
  pick-offs.
- **`cost` = deterministic compute metering — the crux.** Hardware perf counters aren't bit-reproducible
  (run-to-run jitter), which would break seed-replay. Instead meter *work deterministically*: count Python
  bytecode ops (settrace opcode counting) or a counted IR, mapped to virtual ns. Rewarding "less work" ≈
  rewarding tighter code, reproducibly. **[D-L1a]**
- **Event SDK:** `on_md(delta)`, `on_trade(t)`, `on_timer(ts)`, `send() / cancel()`. You act when woken, not
  once per tick. L0's `on_step` becomes a thin shim over this API.
- Reproducible, fair, Python-viable. The "infra matters" story here is **algorithmic** latency (do less work),
  not I/O or NIC tricks.

## 5. L2a — Real, you host

- **Real-time core** pinned to an isolated core, **busy-polling SPSC ring buffers** from each participant;
  receipt `ts` from `rdtsc` at pull time; ties by arrival seq.
- **Participants** are processes, each pinned to its **own dedicated isolated core** (`isolcpus`, `nohz_full`,
  affinity); turbo / frequency scaling disabled for stable timing. Identical cores ⇒ hardware-equalized ⇒ the
  race measures *code*, not silicon.
- **Feed fairness:** market data published to all participants at **equal latency** (shm broadcast, equal read
  offset). The feed edge is as decisive as the order-path edge — equalize both. **[D-L2a]**
- **Isolation vs latency:** gVisor's syscall jitter is unacceptable on the hot path; isolate with
  seccomp-bpf + namespaces + cgroups + no-net on isolated cores, or compile submissions with a controlled
  toolchain.
- **Determinism → tape-replay:** record every inbound msg with authoritative `(ts, seq)` + every MD event;
  replay re-feeds the core bit-identically. Golden-hash the **tape**, not the seed.

## 6. L2b — Real, they host

- Same real-time core + Sequencer, exposed over the **network** through a gateway; participants connect from
  **their own machines**. Arrival timestamped at the **gateway ingress** (kernel-bypass / NIC timestamping
  optional).
- **Hardware and network are part of the edge** (co-location, kernel bypass, tuned NICs) — maximum realism,
  explicitly *not* hardware-fair.
- Adds session **auth**, **rate limits**, per-session **risk limits + kill-switch**, DDoS protection.
  Untrusted code runs on *their* box (safer for the host); the gateway is the trust boundary.
- Tape-replay as in L2a.

## 7. Continuous-time market (shared by L1 / L2)

Fair price advances in fine ticks (same mean-reverting fixed-point process, core spec §6); **house bots become
event-driven participants** with their own latency, so they can be picked off and can pick off — this is where
adverse selection and the maker/taker fee economics become live. Noise flow = seeded Poisson arrivals. **[D-M]**

## 8. Determinism & replay

| Tier | Reproduce by |
|---|---|
| L0, L1 | **seed** → identical tape hash (CI golden, as today) |
| L2a, L2b | **recorded tape** → identical re-feed (audit / replay; cannot regenerate from seed) |

The tape is the existing canonical JSONL log, extended with `(ts, seq)` per message plus MD events. One replay
path serves all tiers.

## 9. Arena & product

- **Per-tier leagues / leaderboards** — P&L isn't comparable across tiers; the rating/Elo math is shared.
- **Provisioning:** L0/L1 on the existing scheduler + sandbox; L2a needs a pool of isolated-core hosts; L2b
  needs the network gateway + auth.
- **Language policy:** L0/L1 Python-first (any language via a line protocol); L2 ships **C++ and Rust** client
  SDKs (Python allowed but uncompetitive — documented). Answers PRD open-Q "Python only?".

## 10. Phased plan (each phase ships something runnable)

| Phase | Builds | Ships | Done when |
|---|---|---|---|
| **A. Message-stream core** | extract a `Sequencer` (apply `(ts,seq,msg)` / emit MD) under the existing matcher; re-express L0 on it | L0 refactor | existing parity + golden hashes pass **bit-identical** |
| **B. Virtual-time driver + event SDK** | event queue, MD wakeups, async `send/cancel`, arrival = wake + **declared** latency | **L1** (declared) | async reaction works; a latency knob visibly changes fills; seed-reproducible |
| **C. Deterministic cost model** | bytecode/instruction metering → latency | L1 (metered) | two runs → identical tape hash; tighter code → lower latency → better P&L |
| **D. Real-time core + shm + C++ SDK** | isolated-core server, SPSC rings, TSC ts, feed broadcast, seccomp, tape record | **L2a** | two C++ bots race; faster tick-to-trade wins the pick-offs; tape replays bit-identical |
| **E. Network gateway + auth/risk** | expose the gateway, remote clients, ingress ts, rate/risk limits | **L2b** | a remote client competes; HW/network is a measurable edge; tape replays |
| **X. Continuous market + event bots** | continuous fair, event-driven house bots, Poisson noise | folds into B, deepens through D | the house MM can be picked off; fees/rebates bite |

**Status (Dec 22, 2026): A–E all shipped and accepted** (X's continuous fair shipped in B; its event-driven
house bots are parked). Remaining work is tracked only in [/TODO.md](../TODO.md).

**Phase A is the keystone** — a pure refactor with no behavior change — and de-risks everything after it.
**Phase B** delivers ~80% of the realism (async + latency-driven fills) at low risk. **Phase D** is the heaviest
lift (systems + isolation).

## 11. Hard problems (eyes open)

- **Deterministic metering (C)** — bytecode counting models *work done*, not cache/branch reality; a principled
  proxy, not true wall-clock.
- **Measuring real latency fairly (D)** — TSC, CPU pinning, `isolcpus`/`nohz_full`, disabled turbo; its own
  sub-project.
- **Isolation ↔ latency tension (D)** — a security sandbox adds jitter; prefer seccomp over gVisor on the hot
  path.
- **Feed fairness (D)** — equalize market-data delivery or it dominates the ranking.
- **HW fairness vs realism** — L2a equalizes hardware (fair); L2b embraces it as edge (real). That tension *is*
  the deliberate L2a/L2b split.
- **Anti-gaming** — CPU-hogging, clock tricks, spin-to-deny on shared hosts.

## 12. Decisions & open questions

| id | decision | choice | note |
|---|---|---|---|
| D-L1a | L1 latency source | **deterministic cost model** (bytecode/IR count) | declared budget as the Phase-B stub; HW counters rejected (non-reproducible) |
| D-L2a | L2a fairness | **identical isolated cores + equal-latency feed** | measures code, not silicon |
| D-M | market in L1/L2 | **continuous-time, event-driven house bots** | reuses the §6 fixed-point process |
| — | cross-tier P&L | **not comparable → separate leagues** | shared rating math |
| — | language | **Py (L0/L1) · C++/Rust (L2)** | answers PRD open-Q "Python only?" |
| — | transport | **in-proc (L0) · virtual (L1) · shm (L2a) · net (L2b)** | answers PRD open-Q "binding vs protocol?" — both, tiered |
| ✓ | metering granularity | **resolved: uniform cost** (Phase C, D-C1) | per-opcode tables parked until uniform costing is demonstrably gamed |
| ? | L2 submission model | open → [/TODO.md](../TODO.md) item 1 | upload source (controlled compile) vs connect a pre-built binary |
| ? | legal/safety for L2b | open → [/TODO.md](../TODO.md) items 1+3 | remote connections revisit the PRD's isolation + legal stance |
