# Order numbers say nothing

Dec 25, 2026 · **Built.** Measured on the Mac (Python 3.14) and on the Jetson (Linux, ARM, gcc 11.4, Python 3.10).

## Problem

Nobody is told the price ([hidden-price-design.md](hidden-price-design.md)), and the informed traders' orders are
meant to look like the noise traders'. The numbers on orders and trades gave them away.

The match core numbers every accepted order (its id) and counts orders and trades on one clock. Players saw both:
every trade's `.seq`, and the ids of their own orders. An order that is accepted but neither trades nor rests
leaves a hole in those numbers. Almost only one kind of order does that: an informed trader's, when someone else
took the mispriced quote first.

Each hole says the best quote was at least 10 ticks from the hidden price at that moment. Found by the two
independent reviews of the data levels ([data-levels-design.md](data-levels-design.md), Reviewed). It was there
before data levels, in every tier.

## Design

```
match core (real ids, one clock)                 what a player is shown
  order id      1, 2, 3, ...        ──scramble──▶  a number that says nothing about the others
  trade clock   counts orders too   ──count────▶   1, 2, 3, ... counting trades only
        ▲                                               │
        └───────────── turned back on a cancel ◀────────┘
the log, the replay and the golden hashes keep the real ones
```

| id | decision | why |
|---|---|---|
| **D-N1** | **The number a player sees on a trade (`.seq`) counts trades only:** 1, 2, 3, … | Every trade is public, so its count tells nobody anything. It still grows with time, which is all strategies use it for. |
| **D-N2** | **The order ids a player sees are scrambled for each match:** each real id is turned into another number, one to one, by a mapping keyed from the match seed. A cancel is turned back. | A scrambled id says nothing about how many orders came before it, or which of two came first. One to one, so an id still names one order for as long as it lives. |
| **D-N3** | **Scrambled at the edge of the engine, in every tier:** where an observation, a private answer or a feed record is made, and where a cancel comes in. The core, the log and the recording keep the real ids. A cancel is never taken as sent: a number that was never shown is turned back like any other, to a number no order has. | The match, its replay and both golden hashes stay as they are (one exception under Result). If a cancel by a real id could find an order, a player could look for its own orders' real ids by trying small numbers. |
| **D-N4** | **Where the order in a queue matters, it comes from position, not from ids:** the order of `obs.bid_orders` in the Python tiers, the order the records arrive in L2 (`L2Book::ahead_of`). | Ids no longer say who came first. |
| **D-N5** | **No switch to turn it off.** | A setting that puts the leak back would sooner or later be left on. |
| **D-N6** | **The key comes from the match seed through a one-way function** (SipHash, as for a player's own random seed). | The seed already has to stay secret until the match is over, so there is no new secret. One-way, because whoever has the seed has the price: even someone who worked the scramble's keys out would not get the seed from them. In a local run the player knows the seed and could undo the scramble, as they could work out the price. |
| **D-N7** | **The scramble's output for a fixed seed is pinned by a test,** like a golden hash. | A strategy may act on the value of an id, so a match with players replays only if the scramble is the same on every machine and stays the same. |

The mapping is a small block cipher over 62 bits (a Feistel network, 8 rounds, SipHash as the round function,
whole numbers only). 62 bits, so a shown id fits everywhere an id fits today, including the sandbox's limit.

Rejected:
- **Ids that count only orders that rest.** They would still show how many orders others rested between two of
  yours, and orders that only take would need a second kind of id for their fills.
- **Each player numbers its own orders.** At data level 3 everyone sees everyone's resting orders, so those need
  ids everyone shares.
- **Random ids kept in a table.** The same effect with more to store and to get wrong.

## Result

**The attack finds nothing, through either number.** L1, 2,000 ticks, the house bots and one player.

Through the trade numbers: the player only watches, and "holes" are counted as the review of the data levels
counted them. With no gaps left in the numbers, this count is 0 by construction.

| seed | informed orders that left no trace | holes counted before | holes counted now |
|---|---|---|---|
| 7001 | 200 | 202 | 0 |
| 7002 | 198 | 198 | 0 |
| 7003 | 194 | 194 | 0 |

Through the order ids: the player rests one order far from the market at every tick and reads its id. The gap to
the next one's id, less the orders that traded in between, less the market maker's quotes, used to count the
orders that left no trace. The same attack is run on the real ids (taken from the log: what players used to be
shown) and on the ids shown now. Seed 7001; 146 ticks of 1,998 had something to find, so pointing at random is
right 7.3% of the time.

| ids given to the attack | ticks it points at | rightly | finds |
|---|---|---|---|
| real (before) | 158 | 146 (92%) | 146 of 146 |
| shown (now) | 1,659 | 128 (7.7%) | no better than pointing at random |

The review ran it on seeds 7001 to 7003: right 91% to 96% of the time before, 6.8% to 7.7% now against 7.2% to
7.3% at random.

**Orders that neither trade nor rest change nothing anyone else is shown.** The same match is run twice: once
as it is, once with another participant sending up to three such orders at every step. Every number each other
player is handed is then compared (order ids as "the first, second, third id this player has met", because their
values are meant to differ):

| tier, data level 3 | unseen orders added | numbers a player was handed | different |
|---|---|---|---|
| L0, 400 steps | up to 3 a step | 67,043 | none |
| L1, 400 ticks, with wake-ups | up to 3 a tick | 209,638 | none |
| L2, 3,000 orders and cancels from three players | 4,479 | the whole feed (4,390 records) and every answer | none |

The match itself is the same too (positions, cash, volume), while the core's own record, which keeps the real
numbers, differs, as it should.

The review did it the other way round as well: the same match again without exactly those informed orders that
had left no trace. L0 and L1, levels 1 to 3, six seeds: 4,986 orders removed, 29.3 million numbers handed to two
players, none different.

What these comparisons leave out: the time at which a real-time tier does something (see Not included), and the
result a local strategy is handed when the match is over, whose log hash differs. And because ids are compared by
the order they are met in, the comparison says nothing about what an id's value gives away. The next paragraph, the
attack above and the pinned scramble (D-N7) cover that.

**The ids carry no order.** Of the ids a player meets one after another, the next is larger than the one before
about half the time (50% of 2,369 in L0, 50% of 2,484 in L1, 50% of 1,601 on the L2 feed). Sorted by shown id,
50,000 orders are as far from their real order as a random shuffle puts them.

**Nothing else moved.**
- Both golden hashes are unchanged (L0 `9225908678382226453`, L1 `6411077076013563032`).
- The kit's example strategy earns what it did (38,430 a match over 30 matches), and its matches have the hashes
  they had. So do the metered tests, to the last digit.
- One test strategy plays a different match: it used the value of a fill's order id (`order_id % 2`). In-process
  and sandboxed it is still the same match.
- **One exception: a cancel of a number that was never shown.** It finds nothing, as before, but the log and the L2
  recording keep the number it was turned back to, not the number sent (out of range: -1). A match with such
  cancels has another log hash than it had before the fix, and nothing else differs. Found by the review: the
  other 18 logs it compared with `main` were the same byte for byte.
- A player still finds its own orders in the level 3 list, cancels them by the id it was shown, and gets fills
  that name them by that id, in every tier.

**What it costs:** 88 ns for one id on the Mac. In L0 and L1 that is once per order shown; in L2 it is on the
matching thread, not on the one that decides who was first. The L2a race on the Jetson is as it was at every data
level: the faster bot wins at least 1,855 of about 1,860 races, median 1.7 µs, twice at each level.

**The same on Linux.** On the Jetson: 111 engine tests pass in release, under the thread checker and under the
address and undefined-behaviour checkers; both golden hashes and the pinned scramble (D-N7) equal the Mac's; every
kit and arena test passes on Python 3.10; the tables above come out with the same numbers.

**Tests that would catch a mistake.** 27 lines of the fix were broken on purpose, one at a time, and each made
an engine test fail. Two (a weaker scramble that still looks random) did so only once the scramble's output was
pinned (D-N7). Putting the leak back at the Python binding, or showing a player its orders' real ids again, makes
the kit and arena tests fail. The review broke 26 lines of its own choosing: all caught.

## What changes for players

| Before | Now |
|---|---|
| `trade.seq`: a number that grew with every order and every trade | 1, 2, 3, … one per trade |
| order ids: 1, 2, 3, … in the order orders were accepted | large scrambled numbers, different in every match |
| at data level 3, a smaller id at a price was an earlier order | the earlier order is the one earlier in the list. In L2, `L2Book` goes by the order the records came in |

- **A strategy that only cancels by id, and uses `.seq` to tell new trades from old, plays exactly as before.**
- **A strategy that did sums with an id or with `.seq`** (the gap between two, odd or even, larger or smaller)
  plays differently. That is the point.
- **A strategy that took an id for a small number** (a place in a list, say) now raises on every step. The upload
  check shows ids as a match does, so it refuses such a strategy. It used to show 1, 2 and 3: found by the review.
- L2 bots get scrambled ids in every answer and on the feed, and name an order by that id when they cancel.

## Not included

- **The log, the recording and the datasets keep the real numbers.** They are for after the match, when the seed
  and the price are public too.
- **Trusted C++ agents in the engine's own process** (the house bots in L0 and L1) are still handed the core's
  `Trade` records, real numbers included. They do not read them. Players never get those records: the kit's
  binding and the arena's protocol pass on price, size, side and the trade count.
- **Other ways to tell informed orders from noise** are as they were ([hidden-price-design.md](hidden-price-design.md),
  Not included): an informed order stops 10 ticks short of the price, a noise order does not.
- **Time, in L2.** An order that leaves no trace still holds the matching thread for 0.1 to 0.3 µs, and whatever
  comes next is that much later. Nobody has tried to read that from a live match, and it has not been measured as
  an attack ([TODO.md](../TODO.md), item 1). In L0 and L1 time is simulated and such an order does not move it,
  and an uploaded strategy may not read the real clock.
- **Strategies stored before this change are not checked again.** The arena tries a strategy when it is uploaded
  or put in to compete. No arena is deployed, so there are none to go through
  ([TODO.md](../TODO.md), item 3).

## Reviewed

One independent review, Dec 25, with the task of breaking the fix. It found no way to detect, count or place the
orders that leave no trace, and no path on which a real id or the core's clock reaches a player.

| what it found | what was done |
|---|---|
| The upload check still showed a strategy the ids 1, 2 and 3. One that used an id as a place in a list was accepted, then raised on 296 of 300 steps. | The check shows ids as a match does; a test uploads such a strategy and expects it refused. |
| A cancel of a number that was never shown changes the L1 log and the L2 recording (the exception under Result). | Kept, and stated: taking such a number as sent would let a cancel find an order by its real id. A test in each tier cancels by small numbers and by the real id. |
| The attack table scored only the trade numbers, which are 0 by construction. Nothing scored the order ids. | The attack through order ids is a test, with the real ids as its control. |
| The "changes nothing" tests leave out time and the end-of-match result, and say nothing about an id's value. | Stated under Result. |

Tried and failed, measured: the two attacks above; removing the real informed orders (36 pairs of matches); 6,000
orders and cancels of eight kinds without a trace on the L2 wire at each level, with every field of every record
compared; every message of six sandboxed matches; the scramble with up to a million ids whose real order is known
(bit bias, neighbours, rank, equal halves: all at chance; no two alike in 5 million; turned back 1.8 million
times). Not tried: the live L2a and L2b engines, beyond what their own tests do.
