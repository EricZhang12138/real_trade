# Strategy Kit — Design Spec (M2)

Dec 14, 2026 · Draft for sign-off

> **Dec 24, 2026: nobody is told the price any more** ([hidden-price-design.md](hidden-price-design.md)).
> `obs.signal` is gone, so the `SignalTaker` below no longer runs. The example market maker quotes around
> `obs.others_mid`. Trades show `.px`, `.qty`, `.aggressor`, `.seq`. The current API is in `kit/GUIDE.md`.

Milestone 2 of the [PRD](../PRDs/Trading%20playground%20PRD.md): the Python strategy interface, a local
runner, an example strategy, sample data, and a short guide. **Done when:** an outside tester writes a
strategy that beats the house bots using only the guide. M2 is the cheap demand test *before* the arena.

Decisions already taken: **in-process binding (nanobind)**, **Python-only for v1**, **lean packaging**
(build-from-source now, cross-platform wheels later). **[D#]** = decisions in §11.

## 1. Scope
- **In:** nanobind binding of the M1 core, a Pythonic `Strategy` base, a `tp-run` CLI + `run_match` API
  (offline vs house bots → profit + canonical log), one example strategy, a sample dataset + loader, and
  `GUIDE.md`. Reuses the `engine/` core and its JSONL log unchanged.
- **Out (since shipped in M3/M4):** sandboxing, upload, scheduler, leaderboard, the out-of-process arena
  bridge (see arena-design.md / open-beta-design.md). Prebuilt wheels: parked ([/TODO.md](../TODO.md), end).

## 2. Architecture
```
Python strategy (user)  ─subclasses─►  Strategy (pure Python, buffers orders)
                                             │  wraps
                                             ▼
                              PyAgent  (nanobind trampoline : public tp::Agent)
                                             │  act(Observation&, Rng&)  called each step
                                             ▼
                              tp_core  (the M1 C++ engine, unchanged)
```
- A nanobind extension `tradingplayground._core` links the existing `tp_core` library (via
  `add_subdirectory(../engine)`), exposes `MatchConfig`, `run_match`, and the `Observation`/`Action`
  data types, and provides a **trampoline** so a Python object can implement `tp::Agent::act`.
- Each step the engine calls into Python with a converted `Observation`; the strategy buffers orders;
  the trampoline returns a C++ `Action`. Copies per step are fine (low latency is a non-goal).
- The player is just one more participant appended to the house bots (`make_house_agents` + the PyAgent).

## 3. Strategy interface
```python
from tradingplayground import Strategy, Side

class SignalTaker(Strategy):
    def __init__(self, margin=25, size=5):
        self.margin, self.size = margin, size

    def on_start(self, config): ...          # optional
    def on_step(self, obs):                  # called once per step
        if obs.best_ask is not None and obs.signal - obs.mid > self.margin:
            self.market(Side.BUY, self.size)
        elif obs.best_bid is not None and obs.mid - obs.signal > self.margin:
            self.market(Side.SELL, self.size)
    def on_end(self, result): ...            # optional
```
- **Observation:** `step`, `steps_remaining`, `signal`, `position`, `cash`, `book` (`.bids`/`.asks` as
  `[(px, qty)]`, best-first), `best_bid`/`best_ask`/`mid` helpers, `recent_trades`, `own_orders`.
- **Actions (buffered):** `self.limit(side, px, qty)`, `self.market(side, qty)`, `self.cancel(order_id)`
  — applied as cancels-then-orders, matching the engine. **[D4]**
- **Randomness:** `self.rng` is the agent's seeded sub-stream (`below(n)`, `uniform(lo, hi)`). Prices and
  qtys are **integers (ticks)**; non-int orders raise a clear error.
- **Limits:** per-step wall-clock + memory budgets are part of the contract (§4); the guide states them.

## 4. Local runner
- **CLI:** `tp-run my_strategy.py [--seed N] [--steps N] [--matches K] [--out log.jsonl]`. Imports the
  file, finds the `Strategy` subclass, runs it against the default house market, prints **profit, rank,
  volume**. `--matches K` runs K seeds and reports average/median profit + win-rate (rankings come from
  many matches, so the tester sees consistency, not one lucky run). **[D5]**
- **API:** `result = run_match(SignalTaker(margin=20), seed=42, steps=2000)` → `result.pnl/rank/volume`.
- **Full log:** `--out` writes the M1 canonical JSONL (replayable, and the dataset format).
- **Robustness:** a `on_step` exception is caught, logged, and treated as "no action this step"; a hard
  per-step time overrun is warned locally (hard-killed only in the arena). A buggy strategy never crashes
  the match. **[D6]**

## 5. Example strategy
A simple **market maker** (`MarketMaker`): posts a two-sided quote around its signal, leans the quote
against inventory to stay flat, refreshes each step. Empirically **making beats taking** here — a taker
pays the spread every trade, a maker earns it — so a signal-taker loses while this maker is profitable
in ~100% of matches and outranks the house MM ~70% of the time. Deliberately beatable: tune
`half_spread`/`inventory_skew`, scale size, or pull a side near the limit. **[D7]**

## 6. Sample data
Ship one `data/sample_match.jsonl` (produced by `tp-run --out`) plus `tradingplayground.data.load(path)`
yielding per-step `fair`, book snapshots, and trades for research. Same format the arena will publish. **[D8]**

## 7. Guide (`GUIDE.md`)
The only thing the outside tester gets. Sections: install → write your first strategy (the interface) →
run it → read results → iterate; the rules (integer tick prices, position limit, step/time limits,
**determinism: use `self.rng`, no wall-clock / unseeded RNG**); using the sample data. Short by design.

## 8. Packaging & layout
```
trading_games/
  engine/                         # C++ core (M1, unchanged)
  kit/
    pyproject.toml                # scikit-build-core + nanobind; build-from-source
    CMakeLists.txt                # add_subdirectory(../engine); builds _core from bindings.cpp
    src/bindings.cpp              # nanobind module + PyAgent trampoline
    src/tradingplayground/        # __init__, strategy.py, runner.py, cli.py, data.py
    examples/example_strategy.py
    data/sample_match.jsonl
    GUIDE.md
```
- `pip install ./kit` builds from source (needs a C++ compiler + CMake — a coding tester has these).
  Entry point `tp-run = tradingplayground.cli:main`. Python 3.9+. Cross-platform wheels via `cibuildwheel`
  are parked ([/TODO.md](../TODO.md), end). **[D2]**

## 9. Determinism & parity
- The C++ engine stays **integer-only and deterministic**. With a Python strategy, *whole-match*
  reproducibility also needs the **strategy** to be deterministic — same Observation ⇒ same integer
  orders. FP inside a strategy is fine on one machine; across machines it's the author's responsibility
  (the arena will pin the runtime). The guide says: use `self.rng`, avoid wall-clock / unseeded RNG.
- **In-process now vs. out-of-process arena later → identical matches**, because the strategy only ever
  sees the integer `Observation` and returns an integer `Action`. That's why deferring the arena bridge
  costs nothing and "the same simulator powers research and competition" holds.
- `tp-run --out` replays to the same `log_hash`; the hash now also covers the strategy's behavior.

## 10. Tests / done-when
- **Binding smoke:** a trivial 2-line strategy runs a full match in-process without error.
- **Example beats bots:** `SignalTaker` has positive mean profit and >50% win-rate over K seeds (asserted
  in CI) — the machine proxy for the human done-when.
- **Determinism carries through Python:** same seed + same strategy ⇒ identical `log_hash`, twice.
- **Fresh-env install:** `pip install ./kit && tp-run examples/example_strategy.py` works from clean.
- **Human gate:** an outside tester beats the bots using only `GUIDE.md`.

## 11. Decisions & open questions
| id | decision | choice | note |
|---|---|---|---|
| D1 | Python↔C++ bridge | **in-process (nanobind trampoline)** | arena adapter since shipped in M3 (§9) |
| D2 | packaging | **build-from-source now** | cross-platform wheels later |
| D3 | language | **Python only (v1)** | PRD open question — revisit post-beta |
| D4 | strategy API | buffered `self.limit/market/cancel` | vs. return-a-list (functional) |
| D5 | runner default | single match + opt-in `--matches K` | surfaces consistency |
| D6 | strategy errors | catch → skip step (local) | hard-kill in arena |
| D7 | example | one market maker (beatable) | taker loses — making earns the spread |
| D8 | sample data | reuse canonical JSONL + loader | one sample file for now |
