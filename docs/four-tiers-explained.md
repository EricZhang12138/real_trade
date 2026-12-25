# The four execution tiers, explained

Dec 22, 2026 · A guided tour for a beginner-to-midlevel engineer. All four tiers are built, tested, and
racing. **Open [`Diagram/trading-tiers-map.html`](Diagram/trading-tiers-map.html) in a browser alongside
this doc** — it's the same story as an interactive picture: pick a tier tab, hover any box for its
explanation, press ▶ to follow one order end-to-end.

This doc tells you three things per tier: *what it is*, *the key design decisions and why*, and *which
parts of the code make it real* — plus the measured numbers that prove each one works.

> **On the numbers below.** The latencies, race outcomes and Elo spreads quoted here are representative
> readings from specific runs on the dev hardware (Jetson Orin Nano / this Mac) via the named harnesses
> (`l2a_race`, `l2b_race`, `bench_ring`, `bench_clock`, `test_leagues`) — reproduce them by running those,
> not by reading a constant. They are *not* CI-asserted: the automated tests pin the deterministic golden
> hashes and the *relational* facts (e.g. tighter code out-Elos its wasteful twin; a handicapped sniper
> loses), not these exact magnitudes, which move with hardware and CPython version.

---

## 0 · The one idea everything hangs on

A matching engine is **deterministic given the sequence of messages it receives**. Feed it the same orders
in the same order, and the same trades happen, every time. The only genuinely unpredictable thing in a real
market is *when* each message arrives.

So the whole system is one shared core plus four interchangeable "drivers", and each driver answers exactly
one question differently: **who gets to be first?**

```
                           ┌───────────────── the only thing that varies ─────────────────┐
                           │                                                              │
  participant ──msg──▶  DRIVER: assigns each message its place in line, as (ts, seq)      │
                           │   L0: dice (seeded shuffle)      L2a: hardware clock at pull │
                           │   L1: virtual arrival time       L2b: whenever the wire lands it
                           ▼
                     ┌───────────┐     ┌──────────────────────────────────────────┐
                     │ Sequencer │────▶│  MATCH CORE  (same bytes in every tier)  │
                     │ (ts, seq) │     │  validate → book: price-time match       │
                     └───────────┘     │  → fees + settle → tape (FNV-1a hash)    │
                                       └──────────────────────────────────────────┘
```

| Tier | Clock | Transport | "Fast" means | Reproduce a match by | Language |
|---|---|---|---|---|---|
| **L0** Round | virtual, lock-step | in-process / sandbox pipe | nothing (by design) | seed | Python |
| **L1** Modeled | virtual, event-driven | one event queue | *doing less work* | seed | Python |
| **L2a** You-host | real (ARM timer) | shared-memory rings | real tick-to-trade, equal HW | recorded tape | C++ |
| **L2b** They-host | real (ARM timer) | TCP over a real wire | tick-to-trade **+ the wire** | recorded tape | C++ |

Four vocabulary items used throughout:

- **Tick-to-trade** — the time from "new market data appears" to "your order reaches the matcher". The
  thing every tier above L0 is really measuring.
- **Pick-off** — market data moves, a market maker's resting quote is now mispriced ("stale"), and whoever
  reaches it first trades at the old price for near-free profit. Pick-off races are the purest test of
  latency, so every tier's acceptance test is some form of pick-off race.
- **The hidden price** — the asset has a *fair price* that no player is told, in any tier (since Dec 24,
  2026). It values what everyone holds at the end. The house's *informed traders* are the only ones who
  trade on it; their buying and selling is how it reaches the order book, and players read it from there
  ([design](hidden-price-design.md)). The bots in the pick-off races below are our own informed bots: they
  are given the match seed and follow the price themselves. In L2 the whole house line-up joins the match as
  programs, the way players do ([design](l2-house-bots-design.md); try `engine/build/l2_market`).
  The numbers players see say nothing about it either: a trade carries a count of trades, and order ids are
  scrambled for each match ([design](order-numbers-design.md)). The core's own numbers, which count every order,
  stay in the log.
- **The data level** — how much of the book players are shown, set per match and the same in every tier (since
  Dec 25, 2026; [design](data-levels-design.md)): **1** = the best bid and ask, **2** = every price with its total
  size (the default), **3** = every resting order as well, in queue order. It is a different thing from the tier:
  "L1 at data level 3" is a Python strategy on the modeled-latency tier that sees every order. It changes what
  players see and nothing else: the same match at another level has the same hash.

---

## 1 · The shared core (identical in all four tiers)

Everything below was written once and is reused byte-for-byte by every tier. If you understand this
section, each tier is "just" a new way to feed it.

```
            apply(ts, seq, msg)          one message at a time, in (ts, seq) order
                    │
   ┌────────────────▼───────────────────────────────────────────────┐
   │ 1 validate   px/qty bounds, position limit → reject w/ reason  │
   │ 2 match      against the book: price-time priority             │
   │ 3 settle     cash/position both sides, maker/taker fees        │
   │ 4 record     one JSONL line → running FNV-1a hash (the tape)   │
   └────────────────────────────────────────────────────────────────┘
```

**Price-time priority** (the book's one rule): best price trades first; at the same price, whoever *arrived
earlier* trades first. That second clause is why the driver's (ts, seq) assignment is the entire game.

```
      BIDS (buy)              ASKS (sell)
   10'000 × 5  ◀ best    ▶  10'020 × 3   ← an incoming "buy at 10'030"
   9'990  × 2               10'030 × 7      fills 10'020 first (better price),
                                            then 10'030 — FIFO within each price
```

**The determinism contract** — the product's defining property is that any match can be re-run
bit-identically. Three rules make that true:

1. **Integers only** on anything that affects an outcome. No floats, ever — floating point rounds
   differently across compilers/CPUs. Division uses one fixed rule (`round_div`, round-half-to-even).
2. **All randomness is seeded** and split into named streams (`market`, `agent:3`, `match:shuffle`…) so
   adding a consumer never shifts anyone else's numbers.
3. **Everything is hashed as it happens.** Every record mixes into an FNV-1a hash — the match's
   fingerprint. Tests pin "golden" hashes; if any change lands that alters any outcome anywhere, a golden
   test screams. (Proven portable: the same hashes come out of an x86-ish Mac and an ARM Jetson.)

| Part | File | One-liner |
|---|---|---|
| Match core | `engine/{include/tp,src}/match_core.*` | `apply(ts,seq,msg)`, validation, STP, fees |
| Order book | `engine/src/book.cpp` | price-time FIFO book |
| Market model | `engine/include/tp/market.hpp` | seeded fair price: a random walk in a band, hidden from players (integer) |
| House bots | `engine/include/tp/bots.hpp` (L0, L1) · `l2_house.hpp` (L2) | market maker, noise traders, informed traders (the only ones who trade on the price) |
| Tape | `engine/src/log.cpp` | JSONL + FNV-1a running hash |
| RNG | `engine/include/tp/rng.hpp` | xoshiro256** + named sub-streams |

---

## 2 · L0 — Round-based: speed cannot matter

*The map's green tab.* The beginner league and the baseline: pure strategy quality, zero infrastructure
skill.

```
   every step:   ┌────────────────┐   ┌───────────────────┐   ┌──────────────────────┐
   all players ─▶│ poll everyone  │──▶│ 🎲 seeded shuffle │──▶│ flatten → (ts=step,  │──▶ core
                 │ same snapshot  │   │  (Fisher-Yates)   │   │        seq=position) │
                 └────────────────┘   └───────────────────┘   └──────────────────────┘
```

**Key decisions**

| Decision | Why |
|---|---|
| Lock-step rounds: everyone sees the *same* snapshot and answers "simultaneously" | removes reaction speed from the game entirely |
| Priority by **seeded shuffle**, not arrival | without it, "same time" ties would resolve by player index — player 0 would win every race, forever. Dice are fair; *seeded* dice are fair **and** reproducible |
| Market data is the *next step's* snapshot | you can never react within a step, which is what makes polling + shuffling sufficient |
| The snapshot is cut to the match's **data level** (also in L1) | one book, three views: the top, every price, or every order with its place in the queue |

**Key parts:** driver `engine/src/engine.cpp` (`step_once`: poll → shuffle on the `match:shuffle` stream →
apply). Python strategies implement `on_step(obs)`; the same code runs in-process (dev) or in an NDJSON
sandbox subprocess (arena) and produces bit-identical matches.

---

## 3 · L1 — Modeled latency: the work your code does *is* your latency

*The amber tab.* Still virtual time, still seed-reproducible, still Python — but now reacting earlier wins,
and "earlier" is earned by writing tighter code.

```
  MarketTick (every 1ms of virtual time)
      │ advances the seeded fair price, wakes everyone
      ▼
  🎲 wake shuffle ──▶ ⏱ opcode meter ──▶ order arrives at:  wake + feed + METERED COST
      (l1:wake)         runs your on_md                           │
                        counting every bytecode                   ▼
                                                   ┌────────────────────────────┐
                                                   │ event queue sorted (ts,seq)│──▶ core
                                                   │  tight bot   · t + 3 µs    │
                                                   │  wasteful bot· t + 48 µs   │
                                                   └────────────────────────────┘
```

**How the meter works.** Your `on_md(obs)` runs under CPython's instrumentation hooks; the host counts
every bytecode executed and every call into C, then converts: `cost = opcodes × 10ns + C-calls × 50ns`.
That cost is added to your order's arrival time. Do less work → arrive earlier → win the queue position.

**Key decisions**

| Decision | Why |
|---|---|
| Meter *work done* (bytecode counts), not wall-clock or hardware counters | hardware timing is never bit-reproducible run to run; counting instructions is. Same code ⇒ same count ⇒ same match hash — determinism survives |
| Counts are **environment- and CPython-version-canonical**; the sandbox host is the official meter; each match records which CPython metered it (`Match.runtime`) | the same source compiles to different bytecode on different Pythons — so the league pins its "unit of account" and an interpreter upgrade is a new season, not silent re-pricing |
| Per-tick **wake shuffle** (`l1:wake` stream) | equal-cost orders tie on (ts, seq), and seq is assignment order — a fixed wake order would hand player 0 every tie, the exact bias L0's shuffle kills. Found in the bug-review pass; L1's golden hash was re-pinned |
| **Wake-ups between ticks**, opt-in: `on_trade`, `on_fill`, `on_reject`. One thing at a time: events that arrive while your code is busy wait and come as one batch | lets a strategy react to its own fills as L2 bots do, without letting slow code run several handlers at once. Noise traders' orders are spread across the tick so there is something to react to ([design](l1-event-wakeups-design.md)) |
| **Tamper-resistant metering** (D-C5, rebuilt Dec 24: [design](sandbox-metering-design.md)): uploads are checked before they run and may not reach into the interpreter; strategy code runs in one measured place only; the meter is owned by the host, never by the strategy object; invoking any hook-control / frame-introspection function trips a wire; tampering forfeits the match | strategy code shares the process with the meter, so a cheater could forge a zero cost. Key insight: *re-run-and-compare detects nothing* — a deterministic cheater reproduces its own forged costs. The meter itself had to become unreachable and tamper-evident |

**Proof it works:** two market makers posting identical quotes, one after a pointless 30k-iteration loop —
the tight one earns +27k where the wasteful twin loses −12k (its quotes are always a tick out of date), and
outranks it ~1052 vs ~948 on the league board. The forging attack produces a *bit-identical* match to its clean twin (inert), and a hook-killer
never trades again from its first tamper.

**Key parts:** driver `engine/src/l1_engine.cpp` + `events.hpp` (the (ts,seq) priority queue); meter
`kit/src/tradingplayground/metering.py` (dev copy) and `arena/src/arena/host.py` (the canonical, hardened
one); design history in `l1-modeled-latency-design.md` §10.

---

## 4 · L2a — Real time, you host: real clock, equal hardware

*The violet tab.* Virtual time ends here. Real nanoseconds on real silicon (a Jetson Orin Nano), every
participant pinned to its own CPU core — identical cores, so the race measures **code, not hardware**.

```
  C++ bot · core 1 ──┐ 64-byte msgs
  C++ bot · core 2 ──┼──▶ order rings (shm, one per bot) ─▶ 🎲 sweep ─▶ ⏱ stamp ──▶ core
  C++ bot · core 3 ──┘        lock-free, ~192 ns/hop        random      cntvct_el0
        ▲  ▲                                                start+dir   at pull time
        │  └──────── private ack ring ◀── your order-id · fills · STP drops
        └─────────── BroadcastLog ◀────── ONE copy of the feed; every bot reads the same slot
                                           (last slot reserved so End always arrives)
```

Three transport pieces worth understanding (each is a classic systems pattern):

- **SPSC ring** (single-producer/single-consumer): a circular buffer with two counters — the writer owns
  `tail`, the reader owns `head`, each on its own cache line so the CPUs never fight over them. Lock-free,
  no kernel involved; one hop measured at ~192 ns.
- **Append-only broadcast log**: the market-data feed is written *once* into shared memory and every bot
  polls the very same slot — nobody can hear the news first. (Feed fairness matters as much as order-path
  fairness: a faster feed is the same advantage as a faster order.) It carries a tick with the best bid and
  ask, every trade, and, from data level 2, every change to the book as it happens: a price's new total
  (level 2) or one order's new size (level 3). A bot that applies them all holds the engine's book; the SDK's
  `L2Book` does it, and at level 3 says how much is ahead of your own order.
- **Hardware timestamp**: the ARM generic timer (`cntvct_el0`, 32 ns resolution) is read at the moment the
  sequencer pulls your message — that receipt time, plus a pull-order tiebreak, is your official (ts, seq).

**Key decisions**

| Decision | Why |
|---|---|
| Reproduce by **tape, not seed**: record every (ts, seq, msg) + every tick; replay re-feeds the core | real timing cannot be regenerated from a seed — the arrivals *are* the randomness. So the recording becomes the ground truth, and `replay(tape)` must re-produce a bit-identical hash (it does, verified on every run) |
| **A dedicated watcher** ([design](l2a-watcher-design.md), added Dec 24): one thread only looks at the ring buffers and timestamps each order as it appears; a second thread does the matching | with one thread doing both, orders that arrived while it was busy matching all looked simultaneous, and a coin flip decided who was first. Now only orders within one quick pass (tens of ns) are ties |
| **Pairwise-fair ties**: each polling pass draws a random start *and direction* | the war story: plain rotation looks fair but ring *i* precedes ring *j* in (n−(j−i))/n of phases — measured exactly 2:1 favoritism at n=3. A core-swap experiment proved the bias followed the player index, not the CPU core → software bug → fixed to an exact ½ per pair |
| Private **ack ring** per bot (your order-id, your fills, your STP drops) | you can't cancel an order whose id you never learned; and the public feed must never leak who is quoting. The id is a scrambled name for the order, in answers and on the feed alike: the real ones count every order, and that count gave the informed traders away |
| An optional **cap on messages per bot per second** (off by default; the rest are refused). With it, the engine checks before the match that the feed log is big enough | from data level 2 every order is on the feed, so without a cap one bot can fill the log for everyone ([design](data-levels-design.md), D-V11) |
| Isolation = pinned cores + (planned) cpuset/IRQ/frequency hardening — **not** gVisor | a syscall-interposing sandbox adds jitter on exactly the path being measured; the fairness boundary here is physical (a core each), the security boundary comes from elsewhere |

**Proof it works:** a sniper handicapped by +20 µs loses the pick-off race **1885 : 2**; with equal delays
the split is ~50/50 across seeds (949/929, …) — the fairness claim, measured. Every tape replays
bit-identically.

**Key parts:** driver `engine/src/l2a_engine.cpp`; transport `spsc_ring.hpp`, `broadcast_log.hpp`,
`shm.hpp`; clock `clock.hpp`; bot SDK `l2a_sdk.hpp`; race harness `apps/l2a_race.cpp`; spec
`l2a-handoff.md` (historical) + tiers design §5.

---

## 5 · L2b — Real time, they host: the wire is the edge

*The rose tab.* The same matching, tape and physics as L2a, but players connect over a network, and the fairness
promise is deliberately **inverted**: your hardware, your network, your problem. This is the tier that works like a
real exchange.

```
  your box                 league host
  C++ bot ══ orders ═════▶ RECEIVER ─▶ one ring buffer ─▶ matcher ─▶ one ring buffer ─▶ SENDER ══▶ every player
            the wire       login · rate limit ·            same code as L2a             never waits ·
            is YOURS       sort by arrival                                              shuffled each time
```

**Key decisions** ([design and results](l2b-gateway-design.md))

| Decision | Why |
|---|---|
| **One ring buffer for everyone's orders**, one receiver and one sender thread however many players | safe because only our own code writes to it. The first version had three threads and two buffers per player, and with 8 players it put 37% of orders in the wrong order |
| **Orders are sorted by when they reached this machine**, as recorded by the operating system | reading connections one after another loses the real order. With this it is 2% with 8 players |
| **The sender never waits:** a player who falls too far behind is cut off | one slow player must not hold up the rest |
| **Two TCP connections** per player (orders + market data), fixed 64-byte records, token login, rate limit | mirrors real exchanges. Refused messages never reach the core or the tape |
| Market data is **deliberately not equalized**; only who is told first is shuffled | L2a equalizes hardware (fair), L2b embraces distance (real) |
| The feed is the same records as L2a's, book changes included | one matching and publishing path for both (`l2_match.cpp`); the network only carries them |

**Proof it works** (Jetson ↔ Mac over a USB network link, same bot):

| sniper | tick-to-trade p50 | P&L |
|---|---|---|
| on the league host | **34 µs** | **+16,805** |
| on the Mac, across the wire | **441 µs** | **−4,293** |

The ~400 µs of wire turns directly into arriving late and paying the spread. Tape: 12,523 events, replay
**IDENTICAL**.

**Key parts:** `engine/src/l2b_engine.cpp`, `arrival_sorter.hpp`; matching shared with L2a in `l2_match.cpp`; client
`l2b_client.hpp` (an `L2aBot` and an `L2bBot` are the same strategy code — `BasicBot<Client>` is templated on the
transport); harness `apps/l2b_race.cpp serve|client`.

---

## 6 · Reproducibility: seed vs tape, in one picture

```
 L0 / L1  (virtual time — the clock is part of the program)
   seed ──▶ [ market RNG · agent RNGs · shuffles · metered costs ] ──▶ the whole match
   ∴ store just the seed; re-running regenerates everything, hash-identical.

 L2a / L2b  (real time — the clock is the physical world)
   world ──▶ arrivals (ts, seq)  ← cannot be regenerated, only RECORDED
   ∴ the tape of (ts, seq, msg) IS the match; replay re-feeds the core, hash-identical.
```

Same hash function, same core, two sources of truth — whichever side of the virtual/real line a tier
lives on. Either way, **every ranked match is auditable bit-for-bit**, which is what makes disputes,
anti-cheat audits, and public datasets possible.

## 7 · The fairness ledger (bugs that *measured* as unfair, then got fixed)

Worth internalizing: fairness bugs are silent — nothing crashes, someone just quietly wins more. All three
were caught by *measuring outcomes*, not by reading code:

| Bug | Symptom | Fix |
|---|---|---|
| L1 equal-latency ties resolved in player-index order | player 0 won every tie, every tick | per-tick seeded wake shuffle (golden re-pinned) |
| L2a rotating poll sweep | lower index won same-sweep races **2:1** (≈65.4% measured; core-swap proved it followed the index) | random start **and direction** per sweep → exactly ½ per pair, confirmed ~50/50 |
| L1m self-reported cost | a forged meter = infinite speed | host-owned, tamper-evident meter; tampering forfeits (D-C5) |

The general lesson: every fairness claim here ends in a number — 1885:2 with a handicap, ~50/50 without,
bit-identical hashes for forgery attempts. If you can't measure the claim, you don't have it.

## 8 · Where to go from here

- **Play with it:** the interactive map (`Diagram/trading-tiers-map.html`), then `l2a_race` / `l2b_race`
  for live races with real numbers.
- **Go deeper per tier:** `execution-tiers-design.md` (the master spec) → `l1-modeled-latency-design.md`,
  `l2a-handoff.md` (historical), `l2b-gateway-design.md`, `arena-leagues-design.md`. What players see of the
  book in each: `data-levels-design.md`.
- **What's left to do:** exactly three things, in [`/TODO.md`](../TODO.md).
