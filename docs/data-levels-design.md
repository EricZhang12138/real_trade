# How much of the book a player sees

Dec 25, 2026 · **Built.** Measured on the Mac (Python 3.14) and on the Jetson (gcc, Python 3.10). The L2 feed
is not yet measured across a real network.

## Problem

L0 and L1 players were shown the whole book by price. L2 players were shown the best bid and ask only. Real
exchanges sell three views of the same book, and the fastest traders buy the richest one. The owner wants all
three, selectable in every execution tier.

| data level | what it shows | where it existed |
|---|---|---|
| **1** top of book | the best bid and ask, with their sizes | L2a, L2b |
| **2** book by price | every price, with the total size resting there | L0, L1 |
| **3** every order | each resting order on its own: id, price, size, in queue order | nowhere |

Trades (price, size, which side crossed) are the same at every level.

"Level" here always means the data level. The execution tiers keep their names (L0, L1, L2a, L2b), so
"L1 at data level 3" is a Python strategy on the modeled-latency tier that is shown every order.

## Design

```
                       ┌─ 1: best bid and ask ────────────┐
order book (one,       │                                   │   Python tiers: what `obs` holds when you are woken
in the match core) ────┼─ 2: + every price, total size ────┼─▶
                       │                                   │   C++ tiers: what the feed sends, change by change
                       └─ 3: + every order, in queue order ┘
```

| id | decision | why |
|---|---|---|
| **D-V1** | **One match setting, `data_level` (1, 2 or 3), read by every tier. Default 2.** | Same meaning everywhere. 2 is what L0 and L1 gave, so nothing there changes. L2 gains the book by price. |
| **D-V2** | **It is set per match, the same for every player in it.** A league sets it for a season (`TP_DATA_LEVEL`, or `TP_DATA_LEVEL_L0` / `_L1M` for one league). Each match records the level it ran at, in the database and in the log's header. A board whose matches were played at more than one level says so. | Players in one book must see the same thing. Results at different levels are not comparable, so the board has to say which one it is. |
| **D-V3** | **No owner on any order, at any level.** A player finds its own orders by their ids, which it already has (`obs.own_orders`, the L2 accept). A compile-time check keeps owners off everything that shows the book. The ids are scrambled for each match and say nothing about which order came first ([order-numbers-design.md](order-numbers-design.md)). | With names you would copy the informed traders ([hidden-price-design.md](hidden-price-design.md), D-P8). |
| **D-V4** | **Python tiers: the book as it is when you are woken, cut to the level.** `obs.bids` / `obs.asks` hold one price each at level 1. `obs.bid_orders` / `obs.ask_orders` hold `(id, px, qty)` for every order at level 3, as tuples, and are `None` below it. `config.data_level` says which level it is. | Reuses how L0 and L1 already work. `None`, not an empty list: a strategy written for level 3 then fails loudly at level 2 instead of trading as if the book were empty. Tuples: nothing to sort or change in place, which would behave differently in the kit and in the sandbox. |
| **D-V5** | **C++ tiers: every change is sent as it happens.** Level 2: a `level` record (side, price, total now resting there), once per price an order touched. Level 3: an `order` record (side, id, price, size it now has open; 0 = gone). They go out before the trades the same order caused. The tick record with the top of the book stays at every level. | The whole book every tick would fill the feed log, which is sized once for the match, and the fuller the book the worse. A record says what something *is now*, so hearing the same one twice changes nothing. |
| **D-V6** | **The match core says what each message changed in the book** (an optional list, like the one for self-trade prevention). | The L2 feed needs it. Nothing about a match's outcome or its hash changes. |
| **D-V7** | **A small helper in the bot SDK, `L2Book`, rebuilds the book from the records.** A bot feeds it from `on_level` / `on_order`. At level 3 it can say how much is ahead of one of your orders (`ahead_of`), going by the order the records came in. | Every player would otherwise write the same hundred lines. A bot that does not want it pays nothing. |
| **D-V8** | **The recorded log always holds the whole book by price, whatever the players were shown.** | The log is the dataset and the replay. It must not depend on a display setting. |
| **D-V9** | **In the sandbox, the code that builds a level 1 or 2 observation is the code it was,** and so is every message but the first, which has one more field. The level 3 tuples are built by a class of their own, inside the measured function. A test pins the code a callback is billed for below level 3. | The metered league bills the work of building the observation. Level 2 results must not move, and nothing of the strategy's may be built outside the meter ([sandbox-metering-design.md](sandbox-metering-design.md), D-S4). |
| **D-V10** | **A strategy has to work at every level a league of the arena plays at.** It is tried once per level when it is uploaded, and again when it is put in to compete. The refusal says at which level it failed. | One strategy competes in every league. A strategy that reads the orders would otherwise be accepted and then raise on every step of a level 2 league. |
| **D-V11** | **L2a can cap the messages a bot may send a second** (`max_msgs_per_sec`; the rest are refused, as in L2b). With a cap, the engine works out how big the feed log can get and refuses to start with a smaller one. Off by default. | From level 2 every order and cancel that is applied is on the feed. Without a cap one bot can fill the log for everyone, on purpose or by requoting on every change it causes itself (found by the review). With one, a full log is a mistake caught before the match. |

**Since Dec 26, 2026** the L2a cap is a steady rate, and what a bot sends over it is not refused: it waits,
unread, in the bot's own ring buffer ([l2a-league-design.md](l2a-league-design.md), D-G6). Refusing each excess
message cost the engine a queue entry and an answer, and a bot that flooded put the whole match behind. The
bound on the feed below holds as before. L2b still refuses.

The feed cannot grow faster than **one record a tick, plus three for every message applied** (one at level 1):
an order resting is one record, and its being filled later is two, the change to the book and the trade. That is
what D-V11's check uses.

Rejected:
- **Each player picks its own level.** Then data is one more thing to trade off against speed. Possible later; not
  what was asked for.
- **The whole book on every L2 tick.** See D-V5.
- **Level 2 capped at 5 or 10 prices,** as some real feeds are. It would change what L0 and L1 players get today.
- **The cap on by default.** It would refuse messages in matches that run fine today. A league sets it.

## Result

**The level changes what players see and nothing else.**

- Both golden hashes are unchanged (L0 `9225908678382226453`, L1 `6411077076013563032`).
- A match of the house bots alone has the same hash at levels 1, 2 and 3, in L0 and in L1: they read only the top
  of the book.
- A match with two players who join the best bid and ask has the same hash at all three levels, while what the
  players were shown differs (800 views compared in L0, 1,485 in L1, with wake-ups and ticks handed over late).
- In L2 the recording and its hash are the same at all three levels for the same stream of orders.

**The book a bot rebuilds from the L2 feed is the engine's book**, compared in full at every tick:

| | ticks checked | records applied | book wrong |
|---|---|---|---|
| A scripted stream of 8,000 orders and cancels (two seeds), level 2 | 1,000 each | about 8,350 `level` | never |
| The same, level 3 (also each order's place in its queue) | 1,000 each | about 8,500 `order` | never |
| Live match over shared memory, house bots and one player, levels 2 and 3 | 400 each | about 5,300 each | never |
| Live match over TCP on one machine, level 3 | 400 | about 5,300 | never |

The independent review compared them after every single message instead, over 200 more streams: no difference.

**What it costs.**

| | level 1 | level 2 | level 3 |
|---|---|---|---|
| L2 feed, house bots and one player, records per tick | about 3.7 | 16.9 | 16.8 |
| Metered league, billed per callback, smallest book | 2,170 ns | 2,170 ns | 2,900 ns |
| Metered league, billed per callback, full book (5 prices and 10 orders a side, 6 own orders, 20 trades) | 9,390 ns | 10,350 ns | 13,240 ns |

- **Level 2 costs a metered strategy what it did before:** 2,840 ns and 10,350 ns on two fixed observations, with
  the sandbox host from `main` and with this one. The metered tests print the same numbers as before the change.
- **Most of the feed is the house market maker:** it takes down and puts up its six quotes whenever it trades.
- **The L2a race is unchanged** (2,000 ticks, 20 µs handicap). On the Jetson (`--cores 0,1,2,3,4`, five runs a
  level, not yet isolated): the faster sniper wins at least 1,845 of about 1,855 at every level, at a median
  1.5 to 1.7 µs from tick to order. One run in fifteen was disturbed (level 1, the first after a build: 1,682 of
  1,755, with a worst-case 0.42 ms). On the Mac: 1,877 or 1,878 of about 1,880 at each level, median 0.7 µs.
- **`l2_market` behaves the same at each level:** the middle of the book stays 38 to 40 ticks from the hidden
  price.
- **The cap works:** a bot that sends 400 orders at once under a cap of 50 a second has 50 applied and 350
  refused, and the match replays the same.

**What a player earns.** The kit's example strategy, 30 matches of 2,000 steps:

| | level 1 | level 2 | level 3 |
|---|---|---|---|
| L0, profit per match (profitable matches) | 3,900 (53%) | 38,400 (100%) | 38,400 (100%) |
| L1, declared latency | 35,000 (100%) | 57,600 (100%) | 57,600 (100%) |
| Steps on which it could not see past its own quotes | 85% (L0), 78% (L1) | 0.1% | 0.1% |

- **Level 1 is a much harder game for a market maker.** The example quotes inside everyone else, so most of the
  time the best bid and ask are its own and it is shown nothing else. A real top-of-book feed has the same gap.
- **Level 3 pays nothing by itself.** The example does not read the orders, so it plays the same match as at
  level 2. Nobody has yet written a strategy that uses its place in the queue.

**Tests that would catch a mistake.** Lines of the new code were broken on purpose, one at a time: 27 of 28
breaks in the engine and 31 of 31 in the arena made a test fail. The one that did not (the queue position also
counting orders on the other side of the book) changes nothing: a bid and an ask never rest at the same price.
Twenty of the breaks came from the independent reviews, and sixteen of those twenty got past my first tests,
which is why the tests were rewritten.

## What changes for players

| Before | Now |
|---|---|
| L0, L1: the whole book by price | the same by default. A league may play at level 1 or 3 |
| no order list | `obs.bid_orders`, `obs.ask_orders` at level 3; `None` otherwise |
| nothing said which view you had | `config.data_level` |
| L2 feed: a tick with the best bid and ask, and the trades | the same, plus every change to the book: `on_level` at level 2 (the default), `on_order` at level 3 |
| L2 bots: no book | `tp::L2Book` rebuilds it; `ahead_of(id)` is your place in the queue |
| `tp-run`, `l2_market`, `l2a_race`, `l2b_race` | take `--data-level 1|2|3` |
| an upload was tried on one observation | it is tried at every level a league plays at, and again when it is put in to compete |
| L2a: no limit on messages | still none by default; `max_msgs_per_sec` sets one |

- **Nothing changes for an existing Python strategy** unless a league is moved off level 2.
- **An L2 bot that ignores the new records behaves as before;** it reads past about 13 more records a tick.

## Not included

- **Python strategies are still shown the book only when woken** (a tick, a trade, their own fill or reject).
  There is no wake-up for a change to the book.
- **No way back into an L2 match.** A bot that joins late, or misses a record, cannot rebuild the book: the feed
  holds changes, not the book. Players can only join before the match today, and the shared-memory log keeps
  every record, so this bites only when the log is too small or once players may rejoin
  ([TODO.md](../TODO.md), item 1).
- **Without a cap, the L2a feed log can still fill** (D-V11): the feed then stops for everyone, ticks included,
  and `l2_market` and `l2a_race` report the match as broken afterwards. In L2b the same flood reaches every
  player's connection, and the slowest is cut off. L2b's cap of 100,000 messages a second was chosen when orders
  did not reach the feed.
- **An older record applied after a newer one brings the old state back.** Nothing here reorders or repeats
  records. Market data over UDP would.
- **Changing a league's level is a new season, and nothing does that for you.** Strategies accepted at the old
  level may raise at the new one (they stay seated, and the match page says what they raised), and the ratings
  were earned on another view (the board says so). Re-checking stored strategies and resetting a board are the
  owner's to do.
- **Data level 1 in L2 is unchanged:** the top of the book at ticks only, not at every change of it.
- **On the Jetson** (gcc, Linux): all the engine tests pass, also under the thread checker and the address
  checker; both golden hashes match the Mac's; the kit and arena tests pass on Python 3.10 (which has no metered
  league).
- **Not tested:** the L2 feed across a real network (TCP was run on one machine only); the gVisor sandbox.

## Reviewed

Two independent reviews, Dec 25: one of the engine and the feed, one attacking the sandbox change. Neither found
a way to get work done unbilled, or anything on the new records that says who owns an order or what the price is.

| found by | what it was | what was done |
|---|---|---|
| both | **Order numbers gave away the informed traders. This was on `main` before data levels.** Orders and trades were numbered by one counter that players saw. An order that is accepted but neither trades nor rests leaves a hole, and almost only informed traders' orders do that. Re-measured: 200 of 202 holes, and 198 of 198, were theirs. | Fixed the same day, as a change of its own: [order-numbers-design.md](order-numbers-design.md). |
| engine | At levels 2 and 3 one bot could fill the L2a feed log for everyone (in a stand-in: full after 1 second). | D-V11. Off by default: a league has to set it. |
| engine | Five one-line breaks that no test caught: a tick handed late to a busy L1 player ignoring the level, the book sent after the trades, a price sent several times, records without a time, a level out of range passed on to players. | A test for each. |
| engine | "Cannot be applied wrongly twice" was too strong (see Not included). | The claim is corrected. |
| engine | The compile-time check for owners looked for two field names. | It looks for four, and is itself checked against records that do have an owner. |
| sandbox | The order lists were one list in the sandbox and a fresh copy in the kit. A strategy that sorted one in place played a different match in each. | Tuples in both (D-V4). `obs.bids` and `obs.asks` have the same difference on `main`; they are left alone, because changing them changes what level 2 is billed. |
| sandbox | A league's level could be changed under strategies accepted at the old one, and the board then mixed both. | D-V10 and D-V2 as they now read; the rest is under Not included. |
| sandbox | 11 of 15 one-line breaks passed the arena test: its strategy ignored most of what it was shown, nothing pinned what level 2 is billed, and no wake-up was metered at level 3. | The strategy depends on every field and its place; the billed code is pinned; wake-ups are metered at each level. |
| sandbox | A level set for a league that does not exist (`TP_DATA_LEVEL_L1`) was ignored. `metered={}` ran a match unmetered. | The arena refuses to start; `{}` is metered. |
