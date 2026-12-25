# Nobody is told the price

Dec 24, 2026 · **Built.** L0 and L1 measured on the Mac. Engine tests and the L2a race also run on the Jetson. The
L2b race was only run on the Mac, over loopback.

## Problem

Players were handed the price. In L0 and L1 each one got `obs.signal`, a private noisy reading of the fair price.
In L2a and L2b every tick broadcast the exact fair price to everyone, so nothing was left but a speed race. No real
exchange tells anyone what a stock is worth. People work it out from what others are willing to buy and sell at.

## Design

```
hidden fair price ──▶ informed traders ──buy below it, sell above it──▶ order book ◀── market maker, noise traders
(a random walk)        (the only ones who trade on it)                    │
                                                                          ▼
                                                    players see the book and the trades. Nothing else.
```

| id | decision | why |
|---|---|---|
| **D-P1** | **No player is sent the fair price, or any estimate of it, in any tier.** `obs.signal` is gone from L0 and L1. The L2 tick no longer carries it. | This is the point. |
| **D-P2** | **The fair price still exists, hidden.** It moves the informed traders, values what everyone holds at the end (`pnl = cash + position × final fair`), and is written to the recording. | Something has to make prices mean something and settle the score. It is shown after the match, for study. |
| **D-P3** | **The fair price now wanders freely** (a random walk, ±20 a step, kept inside 8,000–12,000). It used to be pulled back to the opening price by 1% a step. | With the pull, the opening price is what the asset is really worth, and everyone knows it. Informed traders, who trade away from it, earned almost nothing (table below). Now where the price is, is the best guess of where it ends. |
| **D-P4** | **New house bot: the informed trader** (two by default). It knows the fair price. It buys anything offered at least 10 below it and sells into anything bid at least 10 above, and nothing else. | This is how the price gets into the book. |
| **D-P5** | **Its orders look like a noise trader's:** same sizes (1–5), no fixed timing, and nothing left resting in the book (a new immediate-or-cancel order). | Little but the direction of the flow gives it away. With a resting order, the book would show the price to within 10 ticks. |
| **D-P6** | **The house market maker no longer knows the price.** It keeps 3 quotes each side, 5 units each, around a centre that starts at the opening price. Each unit it sells moves the centre up 4 ticks, each unit it buys moves it down 4. | It learns only by being traded against. Only its own fills move it, so pushing its quotes always costs the spread. |
| **D-P7** | **Noise traders lean back toward flat** (the more they hold, the likelier they sell). | Their random positions used to pile up, and someone has to hold the other side. |
| **D-P7b** | **Noise traders refuse a silly price:** they never trade more than 200 ticks from the fair price. Inside that, price does not move them. | They used to take any price. A player could clear the book and leave a sell order at 1,000,000 for them to hit: +2.2 billion a match in my test, against 38,000 for honest market making. The same player now loses 2.1 million. This hole is older than this change; an independent review of it found it. |
| **D-P8** | **Trades are anonymous:** price, size, and which side crossed (`.aggressor`). Never who. | With names, you would just copy the informed traders. The local kit used to show buyer and seller. |
| **D-P8b** | **The numbers on trades and orders say nothing either** (added Dec 25, 2026: [order-numbers-design.md](order-numbers-design.md)). A trade's `.seq` counts trades only; order ids are scrambled for each match. | They used to come from one counter over every order and trade. Its gaps showed the orders that left no other trace, and those were the informed traders': 200 of 202. |
| **D-P9** | **Informed bots get the price from the match seed.** They re-run the price process themselves. The same in all four tiers, with nothing extra on any wire. The L2 race bots work this way now. | L2 bots are separate programs, some across a network. A private channel for the price would be one more thing to get wrong. |
| **D-P10** | **So the seed stays secret until the match is over.** A sandboxed strategy is given the seed of its own random numbers, made one-way from the match seed (SipHash). The arena draws seeds at random, and one match's seed says nothing about the others in its round. | Whoever has the seed can compute the price, including where it goes next. Before this change the sandbox was sent the match seed, the web app's seeds could be worked out from the number of matches played, and the seeds within a round were consecutive. |
| **D-P11** | **The market maker and the informed traders may hold 1,000 units; players stay at 100.** | To follow the price across its whole range they need room. At 100 units the market maker runs out 400 ticks from the open (100 × 4). |
| **D-P12** | **`obs.others_bid`, `others_ask`, `others_mid`:** the top of the book ignoring your own orders. | Without a signal, players quote around the book. `obs.mid` includes your own quotes, so you would chase yourself. |

Rejected:
- **A private noisy signal in L2 as well.** The owner's call: nobody gets a signal.
- **An informed market maker** quoting around the true price. The middle of the book would be the price.
- **A market maker that follows the last trade.** Two players trading with each other could walk its quotes for free.
- **The engine telling informed bots the price.** L2 needs the seed anyway, so everything uses the seed.

## Result

House bots only, 30 matches of 2000 steps (L0). L1 is within 1 tick and 6% of these.

| | New rules | Without informed traders | Old price (pulled back to the open) |
|---|---|---|---|
| Middle of the book vs fair price, average gap | **39 ticks** | 164 ticks | 38 ticks |
| Informed traders, per match (both) | **+101,000** | – | +2,700 |
| Market maker, per match | +206,000 | +58,000 | +307,000 |
| Noise traders, per match (all three) | −306,000 | −58,000 | −310,000 |

- **The informed traders are what keeps the book close to the price.** The gap is under 94 ticks 95% of the time. The
  price itself ends 770 ticks from the open on average. Without them the book still stays within a few hundred ticks,
  because noise traders stop trading on the side that is more than 200 away (D-P7b).
- **Informed traders never trade at a bad price** (every fill is at least 10 ticks on the right side; 5,403 fills
  checked over 5 matches). They still lose in 13% of matches, because what they hold is valued at wherever the price
  ends.
- **House bots are never refused an order**, and noise traders stay within ±50 (one 3000-step match checked).

What a player can earn (the kit's example: quote both sides of `others_mid`, lean against inventory; 30 matches):

| Quote distance from the middle | Profit per match | Profitable matches |
|---|---|---|
| 10 ticks | −52,000 | 0% |
| **25 ticks (the example)** | **+38,000** | **100%** |
| 35 ticks | +46,000 | 100% |
| 60 ticks | +15,000 | 100% |

- **Too tight and the informed traders take your money; too wide and you rarely trade.** This is the market maker's
  real problem, and it was not in the game before.
- **Leaning with or against recent trades did not help.** I tried both on top of the example. The book already moves
  about as much as each trade is worth.
- **Speed matters in L1 for a new reason:** trades are the only news, and late quotes are quotes at an old price.
  The example earns 44,000 at 1 µs, 31,000 at 300 µs, and loses 11,000 at 1.5 ms (1500 ticks, 10 matches). Against
  an identical twin 20 µs slower it wins 19 of 20. Requoting when filled beats waiting for the tick in 19 of 20.
- **The L2a race on the Jetson is unchanged:** with a 20 µs handicap the faster sniper wins 1853 to 4. A build from
  before this change, run right after, gave 1867 to 4. The race bots' tick-to-trade is about 130 ns higher (1.63 vs
  1.50 µs), because they now work the price out themselves.
- **On the Jetson (gcc, Linux)** all 80 engine tests pass, also under the thread checker, and both golden hashes match
  the Mac's. The kit and arena tests pass there on Python 3.10.
- **Not tested:** the L2b race across the network (Mac loopback only: tape replays identically).

## What changes for players

| Before | Now |
|---|---|
| `obs.signal` | gone. Use `obs.others_mid`, the book and `obs.recent_trades` |
| trades showed `.buyer` and `.seller` (local kit only) | `.px`, `.qty`, `.aggressor`, `.seq` everywhere |
| `config.signal_sigma` | gone |
| price pulled back to 10,000 | price wanders; `config.mu` is only where it opens |
| 4 house bots | 6: market maker, 3 noise traders, 2 informed traders |
| rank 1 was the goal | informed traders usually rank first. Judge by profit |
| L2 tick: fair, best bid, best ask | L2 tick: best bid, best ask |

- **Every strategy written for the old rules must be rewritten.** Upload now refuses a strategy that raises on its
  first step and says why (`'_Obs' object has no attribute 'signal'`). Before, it was accepted and then never traded.
- **Golden hashes re-pinned:** L0 `9225908678382226453`, L1 `6411077076013563032`. The market changed on purpose.
- **Old ratings were earned in a different market.** Resetting them is the owner's call.

## Not included

- **House bots for L2** were not part of this change. They are built now:
  [l2-house-bots-design.md](l2-house-bots-design.md).
- **Immediate-or-cancel orders for Python players.** The match core has them and the L2 wire offers them; the kit
  and the arena do not yet.
- **A sandboxed strategy can still try every seed.** The arena's seeds are 62 random bits, which is out of reach.
  Local and backtest seeds are small numbers, which only lets you cheat against yourself.
- **Informed and noise orders are not identical.** An informed order stops 10 ticks short of the fair price; a noise
  order keeps going up to 200 past it. Over many trades that can be told apart. It is a hint, not the price.
  (Until Dec 25 there was a much stronger one, which is closed: the numbers on orders and trades. See D-P8b.)

## Reviewed

An independent review of the code looked for bugs and for any way a player could still get the price or the seed.
It confirmed the one-way seed, what the sandbox is sent, the L2 wire and the new order type. What it found is fixed
here: the noise traders' silly prices (D-P7b), consecutive seeds within a round (D-P10), a strategy that raised being
billed nothing for the work it had done, an error message that could crash the sandbox host, and upload validation
not looking at trades. Three things it found that are older than this change are in [TODO.md](../TODO.md).
