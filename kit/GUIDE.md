# Trading Playground — Strategy Kit

Write a trading strategy in Python, run it locally against the house bots on a
simulated exchange, and improve it. No real money, no real market data — it's a
game. This is everything you need to get from install to a ranked strategy.

## 1. Install

You need a C++ compiler and CMake (any recent versions). Then:

```sh
pip install ./kit
```

This builds a small native extension from source. (Prebuilt wheels come later.)

> **Editing the kit itself?** `pip install ./kit` installs a *copy* (not an editable/`-e`
> install), so changes to the kit's own Python or C++ sources don't take effect until you
> reinstall: `pip install ./kit --force-reinstall --no-deps`. Prefer that over copying the
> built `_core*.so` into your venv by hand — on macOS an unsigned copied `.so` trips code-signing
> (AMFI) and the interpreter is killed; the pip route self-signs it. (Writing *strategies* needs
> none of this — only editing the kit package does.)

## 2. Write your first strategy

A strategy is a Python class with one method, `on_step`, called once per step.
Inside it you look at an **observation** and queue orders.

```python
from tradingplayground import Strategy, Side

class MyStrategy(Strategy):
    def on_step(self, obs):
        # obs.signal is YOUR noisy estimate of the hidden fair value.
        if obs.best_ask is not None and obs.signal > obs.best_ask + 30:
            self.market(Side.BUY, 5)        # looks cheap -> buy 5
```

**Order helpers** (queue inside `on_step`; prices are integers, in ticks):

| call | meaning |
| --- | --- |
| `self.limit(side, px, qty)` | post a limit order (rests if it doesn't cross) |
| `self.market(side, qty)` | market order — fills now, discards any remainder (IOC) |
| `self.cancel(order_id)` | cancel one of your resting orders |

**The observation** (`obs`):

| field | meaning |
| --- | --- |
| `obs.signal` | your noisy estimate of the true fair value |
| `obs.position`, `obs.cash` | your current inventory and cash |
| `obs.best_bid`, `obs.best_ask`, `obs.mid` | top of book (`None` if that side is empty) |
| `obs.bids`, `obs.asks` | full book as `[(price, qty), …]`, best first |
| `obs.own_orders` | your resting orders (`.id`, `.side`, `.px`, `.qty_open`) |
| `obs.recent_trades` | recent trades (`.px`, `.qty`, …) |
| `obs.step`, `obs.steps_remaining` | where you are in the match |

Optional hooks: `on_start(self, config)` and `on_end(self, result)`.
For randomness use `self.rng` (`self.rng.below(n)`, `self.rng.uniform(lo, hi)`) so
your strategy stays reproducible.

## 3. Run it

```sh
tp-run my_strategy.py                 # one match vs the house bots
tp-run my_strategy.py --matches 50    # 50 seeds -> mean profit + win rate
tp-run my_strategy.py --seed 7 --out match.jsonl   # save the full log
```

Or from Python:

```python
from tradingplayground import run_match
from my_strategy import MyStrategy
r = run_match(MyStrategy, seed=42, steps=2000)
print(r)                              # pnl, rank, volume
```

Rankings come from **many** matches, not one — use `--matches` to see whether
your edge is real or luck.

## 4. The rules

- **One invented asset.** A hidden *fair price* drifts around a mean (it reverts,
  so it won't run away). You never see it directly — only `obs.signal`, a noisy
  reading of it. Everyone's signal noise is independent.
- **Prices are integers (ticks).** Quantities are integers too.
- **Position limit ±100.** An order that could push you past it is rejected.
- **Settlement.** At the end your position is marked at the final fair price;
  `pnl = cash + position × final_fair`.
- **Matching.** Price-time priority; market orders are immediate-or-cancel; you
  can't trade with your own resting order (it's cancelled instead).
- **Per-step time/memory limits** apply (soft locally, enforced in the arena).
- **Be deterministic.** Same inputs must give the same orders — use `self.rng`,
  never the wall clock or an unseeded random source. This is what lets every
  match be replayed and ranked fairly.

## 5. A tip to get started

Taking liquidity (market orders) pays the spread on every trade. *Making*
liquidity — posting limit orders and letting others trade with you — earns it.
See `examples/example_strategy.py` for a market maker that beats the bots; start
there and improve it.

## 6. Reacting between ticks (Tier L1)

On L1 you don't have to wait for the next tick. Define any of these and you are woken as it happens:

| method | called when |
| --- | --- |
| `on_fill(self, obs, fills)` | your own orders traded (`.order_id`, `.side`, `.px`, `.qty`) |
| `on_reject(self, obs, rejects)` | your orders were refused (`.reason`: 1 = position limit, 2 = invalid price or quantity) |
| `on_trade(self, obs, trades)` | anyone traded, you included (`.px`, `.qty`) |

- **Your time counts.** You do one thing at a time. While your code runs, new events wait, then arrive
  together as one list. Code that takes longer than a tick misses ticks.
- **`obs` is fresh, except `obs.signal`:** you only get a new signal on a tick.
- **At most 64 wake-ups per tick;** anything later waits for the next tick.
- L0 ignores these methods.

`examples/reactive_maker.py` is a market maker that requotes on every fill. Run it with
`run_l1_match(ReactiveMaker, metered=True)`.

## 7. Research with past matches

A saved log (`--out match.jsonl`, or `data/sample_match.jsonl`) is downloadable
data you can study offline:

```python
from tradingplayground import data
header, steps, result = data.load("data/sample_match.jsonl")
# header: engine/seed/config + log_hash
# steps[i]: {"t", "fair", "b": bids, "a": asks, "x": trades, "r": rejects}  (integers)
```

Note `fair` is revealed in the log (for study) — during a live match you only get
your `signal`.
