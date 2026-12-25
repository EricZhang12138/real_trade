# L2: the house bots join as programs

Dec 24, 2026 · **Built.** Measured on the Mac and on the Jetson. Follows
[hidden-price-design.md](hidden-price-design.md).

## Problem

In L0 and L1 the market maker, the noise traders and the informed traders live inside the engine. In L2 nothing
lives inside the engine: every participant is a program that joins the match. So an L2 match had no house bots at
all, only the race demos. With the price off the feed, a match between players alone has nothing that connects
the book to the price.

## Design

```
house bots (programs, given the seed) ─┐
                                        ├─▶ shared memory (L2a) or TCP (L2b) ─▶ engine ─▶ feed: book and trades
players (programs, not given it) ──────┘
```

| id | decision | why |
|---|---|---|
| **D-H1** | **House bots are ordinary participants.** They join over shared memory (L2a) or TCP (L2b), in the seats before the players'. Same rules as their L0 and L1 twins. | The owner's earlier decision: our own bots connect like everyone else. Nothing special in the engine. |
| **D-H2** | **They are given the match config, seed included,** and follow the price from it. The market maker does not use it. | Hidden-price D-P9. Nothing extra on any wire. |
| **D-H3** | **They rest when the feed is quiet** (20 µs at a time) instead of spinning a core. The bot loop in the SDK gets a hook for that. | Six more spinning programs would want six more cores, and none of them is racing anyone. |
| **D-H4** | **A trader's order goes out at a random moment in the first 80% of its tick, or not at all.** Past 90% of the tick it is dropped. | As in L1, so that timing does not give the house orders away. And an order is priced from its own tick's price: once that tick is over it is stale. |
| **D-H5** | **Immediate-or-cancel orders on the L2 wire**, for everyone. | The two traders need them so they never pay more than they meant to. A player may want one too. |
| **D-H6** | **A seat can have its own position limit:** 1,000 for the market maker and the informed traders. It is part of the match config. | In L0 and L1 the engine asks the bot. In L2 it cannot, and replaying the recording has to give the same match. |
| **D-H7** | **The market maker tracks its resting orders from the answers it gets,** and requotes only when its ladder changes. If answers stop coming for 4 ticks it goes on without them, and cancels any such order the moment its answer does turn up. | There is no shared view of its orders in L2. An order it forgot would stay in the book for good. |
| **D-H8** | **A bot that was held up acts on the present.** Finding five ticks waiting, the market maker requotes once, for the last. A trader sends nothing for the ticks that are over. | Real time is the one thing L0 and L1 never had. The first version got this wrong (see Reviewed). |
| **D-H9** | **Each bot counts what it dropped.** `l2_market` prints it. The tests judge timing only when the bots kept up (at most one order in ten dropped). | A real-time match depends on the machine. This tells a slow machine apart from a bug. |

## Result

`l2_market`: the six house bots plus one example player that is not told the price. 1500 ticks of 1 ms, seed 42,
one run each. Real time, so the numbers move a little from run to run.

| | L2a, shared memory | L2b, TCP on one machine | L0, for comparison |
|---|---|---|---|
| Gap between the middle of the book and the hidden price, Mac / Jetson | 39 / 40 ticks | 39 / 39 ticks | 39 ticks |
| Informed traders (both), Mac / Jetson | +209,000 / +218,000 | +208,000 / +214,000 | |
| Example player, Mac / Jetson | +34,000 / +25,200 | +23,900 / +31,600 | |
| Trader orders dropped as late, Mac / Jetson | 2 / 2 of about 3,340 | 1 / 4 | |
| Recording replays to the same match | yes | yes | |

- **Without the informed traders** the gap is 214 ticks (Jetson: 219) and the example player loses.
- **Three more seeds** (L2a, Mac): gap 36 to 42 ticks, every recording replays.
- **The race demo is unaffected** by the new hook in the bot loop. On the Jetson, with a 20 µs handicap: 1853 to 6
  and 1849 to 11, and the typical tick-to-trade is 1.63 µs, the same as before the hook.
- **All 90 engine tests pass** on the Mac and on the Jetson (gcc, Linux), also under the thread checker.

## Reviewed

An independent review, Dec 24. The rules matched the L0 and L1 bots line by line, and it found no races. What it
found was time: a bot that had been held up handled every tick it had missed as if it were the present.

| what went wrong | fixed by |
|---|---|
| The market maker counted ticks read, not time. Reading five at once, it gave up on its unanswered orders, sent a second ladder, and forgot the first. | D-H7, D-H8 |
| A trader sent last tick's order when the next tick arrived, priced from a price that was gone. After a hold-up it sent one stale order per missed tick. | D-H4, D-H8 |
| Both live tests failed when the machine was busy, and could not see either fault. | D-H9, and six tests that drive one bot with a clock the test sets |
| `l2_market` with more than about 320,000 ticks filled the feed log and went quiet without saying so. | the log is sized for the match; a full log or a bot that was cut off fails the run |

Measured on the Mac, 600 ticks, same probe before and after. A full set of the market maker's quotes is 6 orders.

| | before | after |
|---|---|---|
| Market maker held up 4 ms: most orders resting, left over at the end | 18, 11 | 6, 4 |
| Whole process frozen 12 ms: most orders resting | 15 | 6 |
| ... informed trades on the wrong side of the price | 16 of 304 | 0 of 344 |
| 10 busy loops on 10 cores, TCP: most orders resting | 38 | 6 |
| ... informed trades on the wrong side of the price | 15 of 314 | 2 of 311 |
| 24 busy loops: most orders resting, left over at the end | 104, 70 | 6, 6 |
| The whole test suite under 16 to 24 busy loops | 6 of 8 runs failed (the reviewer's runs) | 0 of 8 failed |

## Limits

- **On a busy machine the house traders trade less.** They drop what they cannot send in time: about half their
  orders under 16 busy loops on 10 cores. The gap then widens (44 to 147 ticks in those runs). A league needs
  cores for its house bots, like for its players. On a GitHub macOS runner (Dec 25) they dropped 93% and only
  335 units traded in 600 ticks, so the two live tests now judge the traded volume, too, only when the bots
  kept up (D-H9). Before, that one line failed the run.
- **Under delays of many ticks the market maker leaves more than one set of quotes in the book.** It gives up on
  unanswered orders after 4 ticks and quotes again (D-H7), and nothing caps how often. Seen only under the thread
  checker with 18 busy loops on the Jetson's 6 cores: up to 154 orders resting where one set is 6, and the
  shared-memory test fails on it (5 of 6 runs). Not seen on GitHub, even on the runner that dropped 93%.
  Whether to cap it is in [TODO.md](../TODO.md).
- **Under the thread checker the TCP test sits near its limit.** Once on the Jetson, with 9.7% of orders dropped
  (just inside "kept up"), 14% arrived a tick late where 10% is allowed, and the test failed. GitHub's
  thread-checker runs drop about 3.5%.
- **If answers to the market maker's orders are lost, those orders stay in the book.** It can cancel an order only
  once it has been told the order's id. Answers are lost when a bot stops reading for longer than its answer
  buffer holds. The protocol has no cancel-all yet ([TODO.md](../TODO.md)).
- **A recording does not carry the seat limits.** Replaying it needs the same match config. `l2_market` has it; a
  league will have to store it with the recording.
- **Not tested:** house bots and players on different machines.

## Not included

- **Who starts the house bots in a league.** `l2_market` runs them as threads of one program. A league runner would
  start them as separate programs next to the players'. That belongs with the L2 leagues work in
  [TODO.md](../TODO.md).
- **In L2a the house bots are not protected from the players.** All L2a bots run as one user, so a player's program
  could read a house bot's memory, and the seed is in there. This was already open (one user account per bot); it
  now also guards the hidden price. L2b does not have the problem: players are on other machines.
- **Cancel acknowledgements.** The market maker assumes a cancel worked. A fill that crosses its cancel still updates
  its position, so its next ladder is right.
