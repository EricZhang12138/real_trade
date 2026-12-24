# L1 — wake on trades and fills — Design Spec

Dec 24, 2026 · **Built** (W1–W4), except the `l1m` ratings reset, which waits for the owner

Today an L1 strategy only runs on ticks; L2 bots also react to trades and to their own acks as they happen.
This brings that to L1 while keeping it seed-reproducible. Extends
[l1-modeled-latency-design.md](l1-modeled-latency-design.md) §6, which planned `on_trade` but never built it.

## The catch: there was nothing to react to

Measured before the change (3 simple metered players + house bots, 3 seeds × 1000 ticks, 9,448 trades):

| Time since the tick | Trades |
|---|---|
| 0–1 µs | 63.5% |
| 1–10 µs (last player order: 2.1 µs) | 36.5% |
| the rest of the 1 ms tick | **0%** |

Every house order arrives at exactly +1,000 ns, because house bots share one declared latency. A strategy woken
by a trade would find no more order flow until the next tick. So wake-ups (D-W1) only matter together with
spreading the noise traders' orders across the tick (D-W2).

## Decisions

| id | decision | why |
|---|---|---|
| **D-W1** | **Three optional hooks:** `on_trade(obs, trades)` for public trades, `on_fill(obs, fills)` and `on_reject(obs, rejects)` for your own orders. `on_md` on ticks stays as is. | Matches what L2 bots get. `on_reject` also closes today's gap where L1 never tells you an order was refused. |
| **D-W2** | **Noise traders' orders arrive at a seeded random time within the tick**, drawn by the L1 driver from a new `l1:arrival` stream. The house market maker still requotes at +1 µs. | Gives the hooks something to react to. A separate stream leaves L0 and its golden hash untouched. |
| **D-W3** | **One thing at a time.** A strategy is busy until its metered cost has elapsed. Events that arrive meanwhile wait, then come as one batch. | Otherwise slow code could run several handlers at once, which would defeat the metering. It also limits the number of calls. |
| **D-W4** | ~~No new `signal` on a wake-up.~~ **Obsolete since Dec 24:** there is no signal at all ([hidden-price-design.md](hidden-price-design.md)). | – |
| **D-W5** | **Opt-in.** Only strategies that define a hook get the extra wake-ups. House bots stay tick-only. | Existing strategies keep working with no edits. |
| **D-W6** | **At most 64 extra wake-ups per player per tick;** later events wait for the next tick. | Two bots reacting to each other could otherwise loop for the whole tick. |
| **D-W7** | **Wake-ups are events in the existing `(ts, seq)` queue** (the unused `Deliver` kind). Players woken by the same event go in seeded shuffled order. | Same seed, same match. Same tie-fairness rule as ticks. |
| **D-W8** | **Same sandbox messages, plus an event list.** The sandbox host says which hooks exist when the match starts. | Small change to the bridge; metering and tamper checks apply unchanged. |

## What changes for existing play

- **L1 golden hash is re-pinned once** (D-W2). L0 and L2 are untouched.
- **`l1m` ratings should be reset:** the market behaves differently, so old and new results aren't comparable.
- **Code costing more than 1 ms per tick will miss ticks** (D-W3). Today its calls overlap for free.
- **Run time**, 3 players × 1000 ticks in the dev sandbox: 0.5 s ticks only, 1.1 s with `on_fill`, 1.3 s with
  `on_fill` + `on_trade`. gVisor is not measured.

## Build steps

| step | builds | done when |
|---|---|---|
| **W1** | spread noise arrivals (D-W2) | trades spread across the tick; reproducible; golden re-pinned |
| **W2** | engine wake-ups, one-at-a-time, cap (D-W3, 4, 6, 7) | C++ market maker that requotes on a fill beats its tick-only twin. **If it doesn't, stop here and rethink.** |
| **W3** | Python hooks, sandbox, metering (D-W1, 5, 8) | in-process == sandboxed hash; tamper suite green; strategies without hooks unaffected by the hook code |
| **W4** | GUIDE, tiers map, `l1m` reset | an example strategy using `on_fill` ships in the kit |

## Results: does reacting pay?

Two market makers with **identical settings**, one also requoting on its fills. C++, 400 unseen seeds × 1000 ticks:

| Settings (half-spread / skew / size) | Reacts to fills | Tick only | Reacting wins |
|---|---|---|---|
| 70 / 3 / 5 | 76,648 | 52,328 | 100% |
| 70 / 6 / 10 | 70,855 | 44,133 | 98% |
| 35 / 3 / 5 (too tight) | 32,345 | 32,878 | 48% |

- **It pays in competition:** a tick-only maker tuned specifically to beat the reacting one still loses by ~25,600.
- **It doesn't pay alone:** against only the house bots, the best of each kind earn about the same
  (139,996 vs 140,907).
- Requoting blindly at a tight spread is no better than waiting: a quote that was just hit is often mispriced.
- In Python through the metered sandbox, reacting wins 7 of 8 (`arena/tests/test_l1_wakeups.py`).

Not included: `on_timer`, reacting house bots, fair price moving between ticks.

## After the price was hidden (Dec 24)

The numbers above are from the old market, where each maker quoted around a private signal. Nobody is told the
price now ([design](hidden-price-design.md)), so the twins quote around the middle of everyone else's quotes.
Re-measured, C++, 20 seeds × 500 ticks (half-spread / skew / size):

| Settings | Reacts to fills | Tick only | Reacting wins |
|---|---|---|---|
| 25 / 4 / 5 | 5,026 | 2,618 | 18 of 20 |
| 35 / 4 / 5 | 8,209 | 7,963 | 11 of 20 |
| 45 / 4 / 5 | 4,602 | 5,428 | 8 of 20 |

- **Which way round it is has flipped:** reacting now pays at a tight spread and gains nothing at a wide one. A
  wide quote is rarely the one being hit, so there is nothing to react to.
- Reacting to every trade, not only your own fills, wins 20 of 20 at 25 / 4 / 5.
- In Python through the metered sandbox, reacting to fills still wins 7 of 8.
