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
| **D-H4** | **Noise and informed traders send each order at a random moment within the tick.** | As in L1. Otherwise all house orders land right after each tick, and timing alone gives them away. |
| **D-H5** | **Immediate-or-cancel orders on the L2 wire**, for everyone. | The two traders need them so they never pay more than they meant to. A player may want one too. |
| **D-H6** | **A seat can have its own position limit:** 1,000 for the market maker and the informed traders. It is part of the match config. | In L0 and L1 the engine asks the bot. In L2 it cannot, and replaying the recording has to give the same match. |
| **D-H7** | **The market maker tracks its resting orders from the answers it gets,** and requotes only when its ladder changes. | There is no shared view of its orders in L2. If answers stop coming for 4 ticks it stops waiting for them. |

## Result

`l2_market`: the six house bots plus one example player that is not told the price. 1500 ticks of 1 ms, seed 42,
one run each. Real time, so the numbers move a little from run to run.

| | L2a, shared memory | L2b, TCP on one machine | L0, for comparison |
|---|---|---|---|
| Gap between the middle of the book and the hidden price, Mac | 38 ticks | 41 ticks | 39 ticks |
| The same on the Jetson | 39 ticks | 38 ticks | |
| Informed traders (both), Mac | +240,000 | +237,000 | |
| Example player, Mac / Jetson | +21,700 / +21,100 | +18,900 / +30,200 | |
| Recording replays to the same match | yes | yes | |

- **Without the informed traders** the gap is 216 ticks (Jetson: 228) and the example player loses.
- **Three more seeds** (L2a, Mac): gap 36 to 41 ticks, every recording replays.
- **The race demo is unaffected** by the new hook in the bot loop. On the Jetson, with a 20 µs handicap: 1861 to 5
  and 1858 to 7, and the typical tick-to-trade is 1.63 µs, the same as before the hook.
- **On the Jetson (gcc, Linux)** all 84 engine tests pass, also under the thread checker.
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
