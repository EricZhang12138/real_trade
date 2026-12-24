# L2a — a dedicated watcher decides who was first

Dec 24, 2026 · **Built and validated on the Jetson** (Orin Nano, pinned cores, clocks not locked).

## Problem

One thread used to do everything: collect orders from the bots' ring buffers, then match, log and acknowledge
each one. While it was busy with one order, everything that arrived in the meantime looked simultaneous, and a
coin flip decided who was first. A bot that really was earlier could lose.

## Design

```
bots → own ring buffers → WATCHER ──one ordered stream──▶ MATCHER → match core, tape, acks, BroadcastLog
                          (only looks + timestamps)        (everything slow)
```

| id | decision | why |
|---|---|---|
| **D-W1** | **The watcher does nothing but look and timestamp.** It checks each buffer, stamps an order the moment it appears, and appends it to one queue. | The "looks simultaneous" window shrinks from however long matching takes to one pass over the buffers. |
| **D-W2** | **Ticks go through the same queue.** The watcher stamps them; the matcher moves the (hidden) fair price and publishes the top of the book. | One place decides the order of everything, so the tape is always in time order. |
| **D-W3** | **True ties stay random.** Two orders seen in the same pass are 50/50 (random start and direction). | No clock can separate them. A fixed rule would always favour the same bot. |
| **D-W4** | **A full queue makes the watcher wait;** nothing is dropped or reordered. `stream_stalls()` counts it. | Losing an order is worse than a late stamp, and the count shows if it ever happens. |
| **D-W5** | **Cores on the Jetson: watcher + 3 bots on cluster 0, matcher on core 4.** | The race needs equal, fast cores. The matcher can be slower: the order is already decided. |

Rejected: bots stamping their own orders (they can lie); one shared buffer with atomics (a bot can claim a slot
early or tamper with others'); one watcher per bot (needs 3 more cores).

## Result on the Jetson

Share of order pairs applied in the wrong order, by how far apart they were really sent. 3 bots each sending
4 messages per tick, three runs of ~59,000 pairs per version:

| Really apart by | Before | After |
|---|---|---|
| under 50 ns | 42–44% | 42–43% |
| 50–100 ns | 27–30% | 24–26% |
| 100–200 ns | 18–19% | 9–11% |
| 200–400 ns | 12–13% | 4–5% |
| 400–800 ns | 4.8–5.2% | 0.8–1.0% |
| **all pairs** | **6.1–6.5%** | **3.2–3.6%** |

- **A bot that is 100 ns faster** now wins 98% of races. Before, it won 68–84%.
- **A 20 µs handicap** still loses: 2811 to 6. Every tape replays identically, and the L0 and L1 golden hashes match.
- **Prepare the queue's memory up front.** The first version let the OS hand it out on first use. Each time, the
  watcher stalled, and 2–3% of orders sent more than 1.6 µs apart were swapped. Fixed: now 0.6–1.4%.
- **Two equal bots no longer split exactly 50/50.** The one on core 3 wins about 55%. It really does fire first
  about that often, by under 64 ns, and the lean follows the core, not the bot. The old version hid this by
  flipping a coin. A league should rotate players between cores.
- **Measured tick-to-trade is ~0.6 µs higher** (1.5 vs 0.9 µs), because a tick now passes through the queue and the
  matcher before it is published. This is the same for every bot.

## Result on the Mac

Same test, two runs of ~59,000 pairs per version, before the memory fix:

| Really apart by | Before | After |
|---|---|---|
| under 50 ns | 15.6–17.3% | 11.9–12.5% |
| 50–100 ns | 12.2–14.9% | 4.4–5.1% |
| 100–200 ns | 10.6–11.5% | 2.1–2.2% |
| 200–400 ns | 4.3–4.6% | 0.4–0.5% |
| 400–800 ns | 1.0–1.1% | 0.1% |
| **all pairs** | **2.4%** | **0.7%** |

- Below ~50 ns it is still close to a coin flip, as expected.
- With only 2 bots the problem was small to begin with: 0.3–0.4% before, about 0.1% after.
- The Mac cannot pin threads to cores, so treat these as before/after, not as absolute numbers.

L0, L1, the match core, the tape format and replay are unchanged. L2b has its own version of the watcher: a receiver
that reads the network instead of shared memory ([design](l2b-gateway-design.md)).
