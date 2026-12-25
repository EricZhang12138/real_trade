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
        for order in obs.own_orders:        # drop last step's quotes
            self.cancel(order.id)
        mid = obs.others_mid                # the middle of everyone else's quotes
        if mid is not None:
            self.limit(Side.BUY,  mid - 25, 5)   # offer to buy a little below it
            self.limit(Side.SELL, mid + 25, 5)   # and to sell a little above
```

Nobody tells you what the asset is worth. You see the order book and the trades,
and you decide (section 4).

**Order helpers** (queue inside `on_step`; prices are integers, in ticks):

| call | meaning |
| --- | --- |
| `self.limit(side, px, qty)` | post a limit order (rests if it doesn't cross) |
| `self.market(side, qty)` | market order — fills now, discards any remainder (IOC) |
| `self.cancel(order_id)` | cancel one of your resting orders |

**The observation** (`obs`):

| field | meaning |
| --- | --- |
| `obs.position`, `obs.cash` | your current inventory and cash |
| `obs.best_bid`, `obs.best_ask`, `obs.mid` | top of book (`None` if that side is empty) |
| `obs.others_bid`, `obs.others_ask`, `obs.others_mid` | the same, ignoring your own orders |
| `obs.bids`, `obs.asks` | the book by price as `[(price, qty), …]`, best first. How much of it: the *data level*, below |
| `obs.bid_orders`, `obs.ask_orders` | data level 3 only: every resting order as `((id, price, qty), …)`, a tuple you cannot change. `None` at levels 1 and 2 |
| `obs.own_orders` | your resting orders (`.id`, `.side`, `.px`, `.qty_open`) |
| `obs.recent_trades` | the last 10 steps of trades (`.px`, `.qty`, `.aggressor`, `.seq`) |
| `obs.step`, `obs.steps_remaining` | where you are in the match |

- **There is no price signal.** Nothing in `obs` says what the asset is worth.
- **Trades are anonymous.** `.aggressor` is the side that crossed: `Side.BUY` means a buyer took a resting
  sell order, which pushes the price up. You never see who traded.
- **`.seq` counts the trades of the match: 1, 2, 3, …** `recent_trades` overlaps from one step to the next;
  keep the largest `.seq` you have seen to tell new trades from old ones.
- **An order id is only a name.** It is a large scrambled number, different in every match. Use it to cancel
  the order and to recognise it later (as a key in a dictionary, not as a place in a list). Do not compare two
  ids or do sums with them: a larger id is not a later order, and the gap between two says nothing.
- **Use `others_mid`, not `mid`, to place quotes.** `mid` includes your own orders, so quoting around it
  means chasing yourself.

**How much of the book you are shown: the data level.** Every match runs at one data level, the same for
everyone in it. `self.config.data_level` says which.

| level | `obs.bids`, `obs.asks` | `obs.bid_orders`, `obs.ask_orders` |
| --- | --- | --- |
| 1 | the best price on each side, nothing behind it | `None` |
| 2 (the default) | every price, with the total size resting there | `None` |
| 3 | every price | every order on its own: `(id, price, qty)`, best price first, and at one price the order that came first is first |

- **Trades, your own orders, your position and cash are the same at every level.**
- **Level 3 shows your place in the queue.** Your own orders are in the lists under their ids (the ones in
  `obs.own_orders`). Whatever stands before one of them at its price, earlier in the list, is filled before
  it. Nothing says whose the other orders are, and the ids do not say which came first: the list does.
- **Level 1 has a blind spot.** When your own quote is alone at the best price you cannot see what is behind
  it, so `obs.others_bid`, `others_ask` and `others_mid` are `None` then. Measured over 30 matches: the example
  strategy, which quotes inside everyone else, could not see past itself on 85% of steps, and earned 3,900 a
  match at level 1 against 38,400 at level 2.
- **Try a level locally:** `tp-run my_strategy.py --data-level 3`, or `run_match(MyStrategy, data_level=3)`.
- **In the arena each league's leaderboard says which level it plays at.** One strategy competes in every
  league, so if they differ, handle each: `if obs.bid_orders is not None: ...`.

Optional hooks: `on_start(self, config)` and `on_end(self, result)`. `config.mu` is the opening price,
`config.position_limit` your limit, `config.num_steps` the match length, `config.data_level` how much of
the book you are shown.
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

- **One invented asset, and nobody tells you what it is worth.** It has a hidden *fair price* that
  starts at the opening price (10,000) and wanders up and down from there. No player is ever sent it,
  or any estimate of it. You have the order book and the trades.
- **Who you trade with** (the house bots):

  | bot | what it does | uses the fair price? |
  | --- | --- | --- |
  | market maker | always quotes both sides; moves its quotes up when it sells, down when it buys | no |
  | 3 noise traders | buy and sell at random, whatever the price | only to refuse a silly one (over 200 ticks away) |
  | 2 informed traders | buy what is on offer below the fair price, sell what is bid above it | **yes, they trade on it** |

  The informed traders are how the fair price gets into the book: they keep trading until the quotes
  are within about 10 ticks of it. Their orders look like the noise traders': same sizes, no fixed timing.
- **Prices are integers (ticks).** Quantities are integers too.
- **Position limit ±100.** An order that could push you past it is rejected. (The market maker and the
  informed traders are allowed more, so they can follow the price wherever it goes.)
- **Settlement.** At the end your position is marked at the final fair price;
  `pnl = cash + position × final_fair`. This is the only moment the fair price touches you.
- **Standings include the house bots.** The informed traders usually finish on top; they know the price.
  Judge your strategy by its profit over many matches, not by whether it ranked first.
- **Matching.** Price-time priority; market orders are immediate-or-cancel; you
  can't trade with your own resting order (it's cancelled instead).
- **Per-step time/memory limits** apply (soft locally, enforced in the arena).
- **Be deterministic.** Same inputs must give the same orders — use `self.rng`,
  never the wall clock or an unseeded random source. This is what lets every
  match be replayed and ranked fairly.

## 5. A tip to get started

Taking liquidity (market orders) pays the spread on every trade. *Making*
liquidity — posting limit orders and letting others trade with you — earns it.
See `examples/example_strategy.py` for a market maker that makes money in every
test match; start there and improve it.

The catch is the informed traders. When your quote is on the wrong side of the
fair price, they are the ones who trade with you. Measured over 30 matches of
2000 steps, the example earns about 38,000 a match quoting 25 ticks either side
of the middle. At 10 ticks it loses about 52,000, at 60 it earns about 15,000.

## 6. Reacting between ticks (Tier L1)

On L1 you don't have to wait for the next tick. Define any of these and you are woken as it happens:

| method | called when |
| --- | --- |
| `on_fill(self, obs, fills)` | your own orders traded (`.order_id`, `.side`, `.px`, `.qty`) |
| `on_reject(self, obs, rejects)` | your orders were refused (`.reason`: 1 = position limit, 2 = invalid price or quantity) |
| `on_trade(self, obs, trades)` | anyone traded, you included (`.px`, `.qty`, `.aggressor`, `.seq`) |

- **Your time counts.** You do one thing at a time. While your code runs, new events wait, then arrive
  together as one list. Code that takes longer than a tick misses ticks.
- **`obs` is fresh:** the book and your position as they are when you are woken.
- **At most 64 wake-ups per tick;** anything later waits for the next tick.
- **Why speed matters here:** trades are the only news, and they arrive all through the tick. Quotes that
  are late are quotes at an old price.
- L0 ignores these methods.

`examples/reactive_maker.py` is a market maker that requotes on every fill. Run it with
`run_l1_match(ReactiveMaker, metered=True)`.

## 7. What the arena accepts

Locally your strategy is ordinary Python. In the arena it shares a process with the code that measures it, so
only a plain part of Python is accepted. `tp-run` warns you when a file would be refused.

- **Imports:** `tradingplayground` (`Strategy`, `Side`, `OrderType`), `math`, `itertools`, `heapq`, `bisect`, and by
  name: `deque`, `defaultdict`, `Counter`, `OrderedDict`, `namedtuple` (collections); `lru_cache`, `cache`, `reduce`,
  `partial` (functools); `mean`, `median`, `stdev` and friends (statistics); `Enum`, `IntEnum`, `auto`. Nothing else.
- **No `typing`, no `dataclasses`.** Type hints work without an import: `list[int]`, `int | None`. For a small
  record use `namedtuple`, or write the class by hand.
- **Attribute names may not start with an underscore.** Write `self.mid`, not `self._mid`. The exceptions are
  `__init__` and `__name__`, and a namedtuple's `_replace`, `_asdict`, `_make` and `_fields`. You can still define
  methods such as `__init__` or `__repr__` on your own classes.
- **No `.format()` on text.** Use an f-string: `f"{px:>8}"`.
- **In `match`, name the fields:** `case Point(x=a, y=b)`, not `case Point(a, b)`.
- **Not available:** `eval`, `exec`, `compile`, `open`, `input`, `getattr`, `setattr`, `delattr`, `globals`,
  `locals`, `vars`, `dir`, `async` and `await`.
- **Save the file as plain UTF-8.**
- **`print()` goes nowhere in the arena.** It still prints locally.
- **If your code raises,** that callback is skipped and the match goes on. The match page shows how often it
  happened and what the first error said. On the metered league you are still billed for the work done before the
  error.
- **On the metered league every callback costs a little before your code runs:** 2 µs on a small book, about 10 µs
  on a full one (about 13 µs when it also lists every order, data level 3). That is the observation being built,
  and it is the same for everyone.
- **An upload has to work at every data level a league plays at** (section 2). One that reads `obs.bid_orders`
  where a league shows prices only is refused, and the message says at which level it failed.

The reasons are in `docs/sandbox-metering-design.md`.

`Side.BUY` is `0` and `Side.SELL` is `1`, both locally and in the arena, so `==`, `.name`, `.value` and `int(side)`
behave the same in both.

## 8. Research with past matches

A saved log (`--out match.jsonl`, or `data/sample_match.jsonl`) is downloadable
data you can study offline:

```python
from tradingplayground import data
header, steps, result = data.load("data/sample_match.jsonl")
# header: engine/seed/config + log_hash
# steps[i]: {"t", "fair", "b": bids, "a": asks, "x": trades, "r": rejects}  (integers)
```

Note `fair` is revealed in the log, and so is who traded (`x` rows are
`[seq, price, qty, buyer, seller]`, numbered by seat). That is for study after
the match. During a live match you get neither.
