# L1 — Modeled Latency (Phase B) — Design Spec

Dec 21, 2026 · Draft for sign-off

> **Dec 24, 2026: nobody is told the price any more** ([hidden-price-design.md](hidden-price-design.md)). There
> is no `signal` on a tick, the house quoter does not requote around one, and informed traders' orders land at
> a random time in the tick, like noise. The timing model below is unchanged.

> **Dec 24, 2026: the meter's defences were rebuilt** ([sandbox-metering-design.md](sandbox-metering-design.md)).
> D-C5 below describes tripwires inside a measured call. Nineteen of twenty-three ways around them worked, so
> uploads are now checked before they run and strategy code runs in one measured place only.

Implements Tier **L1** from [execution-tiers-design.md](execution-tiers-design.md) §4. Builds on the Phase A
seam: the shared `MatchCore::apply(ts, seq, msg)` (engine/include/tp/match_core.hpp) stays unchanged. This
spec replaces L0's lock-step round + shuffle with a **virtual-time, event-driven driver**, and makes the
market **continuous-time**. Seed-reproducible, Python-viable. **[D#]** refer to the tiers spec.

## Locked decisions (this phase)

| fork | choice | why |
|---|---|---|
| Driver home | **C++ driver, Python strategies** | event queue + tape stay in C++, reusing `MatchCore`/market/log and rhyming with the L2 real-time core (swap virtual clock → TSC later). Python participants are invoked via callbacks that return actions **+ a cost** (declared in B, self-metered in C). |
| Market model | **Continuous-time now** (D-M) | continuous fair + event-driven house bots, so adverse selection and the maker/taker fee economics are live from the start. |
| Latency source (B) | **declared** per-participant `compute_latency_ns` | Phase-B stub; Phase C swaps the declared constant for metered compute. Lower latency → earlier arrival → queue priority / pick-offs. |

## 1. The core idea

A discrete-event simulation. Virtual time is `int64` nanoseconds. A single priority queue orders events by
**`(ts, seq)`**, where `seq` is a monotonic counter assigned at enqueue — so equal-`ts` events fire in
enqueue order, and single-threaded dispatch makes that reproducible. **Arrival order replaces the shuffle:**
the matcher processes order messages in `(ts, seq)` order, so reacting earlier wins.

```
MarketTick ─▶ advance continuous fair ─▶ emit MD (signal/book/trade)
                                           │  deliver at ts + feed_latency
                                           ▼
                                  Deliver(participant, md) ─▶ run handler (on_md/on_trade)
                                           │  emits order/cancel, costs compute_latency
                                           ▼
                                  Apply(msg) at ts + compute_latency ─▶ MatchCore.apply(ts,seq,msg)
                                           │  fills ─▶ new MD events ─▶ (loop)
                                           ▼
                                        tape (canonical log, now keyed by ts,seq)
```

## 2. Events

`MarketTick` (advance fair, emit signal MD) · `Deliver(who, md)` (wake a participant with market data) ·
`Apply(msg)` (a participant's order/cancel reaches the matcher) · `Timer(who)` (a timer the strategy armed).
House bots are participants too — woken by MD, subject to their own latency, so they can be picked off and
can pick off.

## 3. Latency (B = declared)

Each participant carries `compute_latency_ns`. On a `Deliver` at `ts`, the orders its handler emits are
scheduled as `Apply` at `ts + compute_latency_ns`. Market data is delivered to all subscribers at
`ts + feed_latency_ns` (**equal for all** in L1 — feed fairness is not the L1 story; it's L2a's). The knob
that moves P&L is `compute_latency_ns`: a faster bot reacts to a fair move before a slower one and takes the
stale quote.

## 4. Continuous-time market

Reuse `market.hpp` (mean-reverting fixed-point, integer-only) — one `advance()` per `MarketTick`, scheduled
every `tick_interval_ns`. Fair stays exogenous and hidden; `signal:<id>` noise per participant per tick.
House bots:
- **Quoter:** on each signal MD, cancel+requote around its signal (its latency applies).
- **Noise:** woken each tick; with probability `p` (seeded `agent:<id>`) fires a market order. (Per-tick
  Bernoulli arrivals = integer-only, deterministic; true continuous Poisson is a later refinement.)

Tick count = `num_steps`, so RNG draw counts are fixed and the run is seed-reproducible.

## 5. Determinism & tape

L1 reproduces **by seed**, same as L0 (tiers spec §8). The tape extends the canonical JSONL with `(ts, seq)`
per applied message and the MD events; CI pins a new L1 golden hash (distinct from L0's). The `market`,
`signal:<id>`, `agent:<id>` streams carry over; there is **no `match:shuffle`** in L1 — arrival time is the
tiebreak.

## 6. Participant SDK (Python)

New event API, mirrored in the kit and the sandbox host: `on_md(md)`, `on_trade(t)`, `on_timer(ts)`,
`send(order)` / `cancel(id)`, `arm_timer(delay)`. **L0's `on_step` becomes a thin shim**: an adapter that, on
each signal `MarketTick`, builds the familiar `Observation` and calls `on_step`, so existing L0 strategies run
on L1 unchanged (now under latency physics). In C++, `Agent` gains `on_md(...)`; the nanobind adapter forwards
to Python and returns `(Action, cost)`.

## 7. Build increments (each runnable + tested)

| step | builds | done when |
|---|---|---|
| **B1** | DES core: `EventQueue`, virtual clock, `MarketTick` driving the continuous fair; no participants | fair trace == N direct `advance()` calls; two runs identical (seed-reproducible) |
| **B2** | `Deliver`/`Apply` events; event-driven house bots; wire `MatchCore`; settlement + tape | a full native L1 match trades, settles, conserves position/cash; golden hash pinned |
| **B3** | Python event SDK + nanobind binding + sandbox host; `on_step` shim | in-proc == out-of-proc parity for an event strategy and a shimmed L0 strategy |
| **B4** | latency knob + acceptance | lower `compute_latency_ns` → measurably better fills/P&L; seed-reproducible |

## 8. Reused / new

- **Reused unchanged:** `match_core.*` (the `apply` seam), `book.cpp`, `market.hpp`, `config`, `log.cpp` (tape),
  the sandbox isolation, scoring.
- **New:** `engine/include/tp/events.hpp` (event + queue), `engine/{include/tp,src}/l1_engine.*` (the driver),
  `engine/tests/test_l1.cpp`, later the L1 bindings + SDK event methods.
- **Not touched:** `engine.cpp` (the L0 driver) stays as-is — L1 is a sibling driver on the same core.

## 9. Open — all resolved or parked (Dec 22, 2026)

- ~~Metered compute latency~~ — shipped (Phase C, §10 below; tamper-resistance in D-C5).
- ~~`on_trade` wakeups and spread-out noise arrivals~~ — shipped, with `on_fill` / `on_reject`
  ([l1-event-wakeups-design.md](l1-event-wakeups-design.md)). `on_timer` stays parked.
- Live to-dos exist only in [/TODO.md](../TODO.md).

## 10. Phase C — metered compute (addendum, Dec 21 2026)

Replaces the declared `compute_latency_ns` with **measured, deterministic** compute cost **[D-L1a]**: the
tiers-spec acceptance is *two runs → identical tape hash; tighter code → lower latency → better P&L*.

| id | decision | rationale |
|---|---|---|
| **D-C1** | **Meter = opcode count + C-call surcharge.** `sys.settrace` opcode events count executed bytecodes across all Python frames of the strategy's `on_md`; `sys.setprofile` `c_call` events surcharge builtin/extension calls (else pushing work into C builtins is a free lunch). `cost_ns = opcodes·ns_per_opcode + c_calls·ns_per_c_call` (defaults **10 / 50**). | Deterministic for deterministic code (hardware counters are not). Uniform cost resolves the open "granularity" question for now: per-opcode-type tables are deferred until uniform costing is demonstrably gamed. CPython suppresses both hooks while a hook runs, so the meter never counts itself. |
| **D-C2** | **Counts are environment-canonical.** The same source compiles to different bytecode paths against the native kit types vs. the arena's pure-Python shim (`host.py` `_Obs` properties execute opcodes; nanobind properties do not), so counts differ across environments *by construction*. The **sandbox host is the canonical league meter**; kit-local metering uses the identical algorithm for development. Contract: same strategy + same environment + same CPython version ⇒ identical counts ⇒ identical tape hash. | Chasing bit-equal counts across environments means mirroring every SDK type pure-Python in-proc — cost without benefit. L1 leagues run sandboxed anyway. (CPython version recorded per match: `Match.runtime`, arena leagues.) |
| **D-C3** | **Engine seam = per-event reported cost.** `tp::Agent::last_compute_ns()` (default **−1** = unmetered); after each `act()` the L1 driver uses it when ≥ 0, else the declared/default latency. | One additive virtual; house bots stay unmetered so the L1 golden hash is untouched. The driver already orders arrivals by `(ts, seq)` — only the number fed into `ts_arr` changes. |
| **D-C4** | **Transport = optional `cost_ns` on the step reply.** Host meters when the `start` message carries `"metered": true` (+ knobs); `RemoteStrategy` stashes `reply["cost_ns"]` as `_last_cost_ns`; `PyStrategyAgent` reads that attribute after `_act`. | Zero binding-signature churn; old hosts simply omit the field (→ −1 → declared latency). Trusted side reads the count, but the count comes from inside the sandbox — a lying host only hurts its own league standing symmetrically (same meter for everyone); hardening the meter against adversarial hosts is an arena-security item, not Phase C. |

**Not in C:** per-opcode cost tables, cross-version bytecode normalization, a C-accelerated tracer (the pure-
Python tracer is ~10–50× real-time slowdown — fine for match sizes; virtual time is unaffected), floors/caps on
metered cost (feed_latency_ns already models the fixed path).

**Done-when:** engine test — a stub agent reporting lower metered cost beats a higher one (B4 mirror through
the metered path) and the L1 golden is unchanged; kit test — metered match is run-to-run hash-identical, and a
wasteful-loop variant of the same strategy measurably loses; arena test — sandboxed metered match reproduces
(same hash twice) with costs flowing through the NDJSON step reply.

### D-C5 — tamper-resistant host metering (addendum, Dec 22 2026)

Self-reported cost was the known Phase-C cheat: strategy code shares the host process, so it could forge
`_meter`/`_last_cost_ns` or kill the counting hooks and declare itself infinitely fast. (Note: naive
re-run-and-compare detects nothing — a deterministic cheater reproduces its own forged costs.) Closed by
making the host meter tamper-resistant:

- **Host-owned:** the meter lives in the host loop, never on the strategy object; the host builds the step
  reply itself. Forged attributes are inert.
- **Tripwires:** the CALL/c_call hook fires *before* a called function executes, so invoking any of
  `sys.settrace`, `sys.setprofile`, `sys.monitoring.{set_events,register_callback,use_tool_id,free_tool_id}`
  or `_thread.start_new_thread` (threads = unmetered compute + nondeterminism) poisons the meter; after every
  measured call the host verifies the hooks are still exactly as installed; a measured step counting zero
  opcodes is impossible (`_run_step` itself executes opcodes) and poisons too.
- **Forfeit:** a poisoned meter is sticky — that step and every later one replies `cheat` with no orders; the
  trusted worker marks the strategy failed for the match. Honest strategies' counts are bit-identical to
  before (tripwires only add checks, never counts).

Residual surface: ctypes/C-level attacks inside the sandbox. Accepted for now; the backstop — a redundancy
audit (re-run sampled matches, require identical tape hashes) plus the gVisor boundary — is part of the
security review in [/TODO.md](../TODO.md) item 3.
