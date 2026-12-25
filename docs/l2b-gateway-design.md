# L2b — players connect over the network

Dec 24, 2026 · **Built and measured on the Jetson.** Replaces the Dec 22 version, which bridged each player's
connection into L2a's shared memory with three threads and two ring buffers per player.

## Design

```
players ──network──▶ RECEIVER ──one ring buffer──▶ matcher ──one ring buffer──▶ SENDER ──network──▶ players
```

Three threads however many players join. No shared memory: players only ever have a network connection.

| id | decision | why |
|---|---|---|
| **D-E1** | **One ring buffer for everyone's orders.** Only our receiver writes to it. | As on a real exchange. Per-player buffers are only needed where players write memory themselves (L2a). |
| **D-E2** | **Orders are sorted by the time they reached this machine**, as recorded by the operating system (Linux). Ticks are placed in the same order. | Reading connections one by one loses the real order. The single buffer alone does not fix that; the arrival times do. |
| **D-E3** | **Nothing is released until it is safe:** note the time, check every connection, then release everything that arrived before that time. A further 2 µs (`settle_ns`) covers messages already timed but not yet delivered. | Exact, with no guessing about how long to wait. `late()` counts anything that still slips through. |
| **D-E4** | **The sender never waits for a player.** Whoever falls 1 MB behind is cut off. | With one sender, a single slow player could otherwise hold up everyone. |
| **D-E5** | **Who hears news first is shuffled every time.** | One sender has to start with someone. |
| **D-E6** | **Our own bots connect over the network too.** | One way in, same rules for all. |
| **D-E7** | **`run()` returns only after every connected player has been sent End** (or had two seconds to take it). Clients also notice a lost connection at once. | The old gateway could shut down first and leave a player waiting for minutes. |
| **D-E8** | **Two TCP connections per player** (orders, market data), 64-byte records, token login, per-second rate limit answered with reject reason 3. | Unchanged. Refused messages never reach the core or the tape. |

The matching half (`l2_match.*`) is the same code for L2a and L2b, and so are the tape and the replay.

| File | What |
|---|---|
| `l2b_engine.hpp/.cpp` | receiver, sender, joining |
| `arrival_sorter.hpp` | the "release when safe" rule (D-E3) |
| `l2_match.hpp/.cpp` | matching, tape, replies; shared with L2a |
| `l2b_client.hpp` | what a player's bot uses |
| `apps/l2b_race.cpp` | `serve` / `client` race over a real network |

## Results

Exchange on the Jetson, all players on the Mac over the USB network link. Every player sends one order at a random
time within 40 µs of each tick, 4000 ticks. Two runs with 3 players, three with 8:

| | Old gateway | New |
|---|---|---|
| Orders in the wrong order, 3 players | 2.9–3.8% | **0.6–1.1%** |
| Orders in the wrong order, 8 players | 37–39% | **2.1%** |
| ...sent more than 5 µs apart, 8 players | 29–40% | **0.0%** |
| Order to reply, typical, 8 players | 538–555 µs | 512–532 µs |
| Order to reply, slowest 1%, 8 players | 641–662 µs | 569–941 µs |
| Players told the match is over, 8 players | 6–7 of 8 | 8 of 8 |

Same bot near and far (`l2b_race`, 2 runs):

| Bot | Reaction time | P&L |
|---|---|---|
| on the Jetson | 33–35 µs (was 81) | +16,805 / +12,232 |
| on the Mac, across the link | 440–443 µs (was 496) | −4,293 / −9,591 |

- **Orders less than 1 µs apart are still often swapped** (32% with 8 players). Part of that is the network itself: the
  order they are sent in is not always the order they arrive in.
- **The slowest 1% comes from the USB cable, not from us** (see below).
- **macOS** cannot say when a TCP message arrived, so there "arrived" means "when we read it".

## Where the time goes

Every order timed on both sides, 8 players, 3 runs:

| | Typical reply | Slowest 1% |
|---|---|---|
| Total, as the player sees it | 513–523 µs | 992–1146 µs |
| On the Jetson | 104–110 µs | 234–261 µs |
| Network link and the Mac | 409–413 µs | 756–885 µs |

- **The USB link holds small packets back for about 300 µs** to send them together. Proof: with a trickle of other
  packets on the link, the fastest ping drops from ~520 to ~200 µs. The idle link also swings between ~580 and
  ~920 µs from run to run, which explains the good and bad runs above.
- So ~300 µs of the 441 µs "across the link" is this cable's driver, not distance. For real network numbers, use the
  Jetson's Ethernet port.
- **Of the ~105 µs on the Jetson**, 70–80 µs pass before the receiver can release the order. Reading and sorting take
  only ~7 µs of that; the rest is Linux delivering the packet. Matching takes ~2 µs, and answering ~30 µs.

## Limits

- **"1 MB behind" (D-E4) is counted after what the system itself holds.** The sender sees a backlog only once the
  system will take no more for that player: the player's receive buffer first, then our send buffer. Measured
  Dec 25 for a player who never reads, both ends on one machine: 1.2 MB on the Jetson (1.9 MB when sent one
  record at a time), 0.46 MB on the Mac. So such a player is cut off about 2.2 MB behind on Linux, not 1.
  Whether to count that share too is in [/TODO.md](../TODO.md).
- **The cut-off test judges only when the machine got that far.** Its match lasts 0.2 s. A machine too slow to
  get about 19,000 answers out in that time (Linux; 7,500 on the Mac) never fills the system's share, so nobody
  is cut off. The test then says so and checks the rest. The old test failed instead: once on GitHub under the
  thread checker, and on the Jetson under the same checker 3 times in 16 with 12 busy loops, 16 in 16 with 18.
  The new one: 0 in 16 both times, and it still fails every time when the cut-off rule is taken out.

## Not included

TLS, a kill switch, rejoining mid-match, cancelling a player's orders when they disconnect, and market data by UDP
multicast. See [/TODO.md](../TODO.md).
