# L1 — Modeled Latency (Phase B) — Design Spec

Dec 21, 2026 · Draft for sign-off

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

## 9. Open (defer within B / to C, X)

- True continuous Poisson noise arrivals (B keeps per-tick Bernoulli).
- Metered compute latency (Phase C — `compute_latency_ns` becomes bytecode-counted).
- Timer/`on_timer` semantics beyond a simple armed delay.
