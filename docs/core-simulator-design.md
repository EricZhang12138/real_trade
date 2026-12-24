# Core Simulator — Design Spec (M1)

Dec 14, 2026 · Draft for sign-off

> **Superseded as the execution model by [execution-tiers-design.md](execution-tiers-design.md)** (Dec 20, 2026).
> The step-loop in §5 now describes only **Tier L0** (the round-based game). The matching rules (§4), market
> model (§6), determinism arithmetic (§2), agent data types (§7) and canonical log (§9) still hold across all
> tiers. Read the tiers spec first for anything about timing, latency, transport or the async participant API.

> **Dec 24, 2026: nobody is told the price any more** ([hidden-price-design.md](hidden-price-design.md)). The
> per-agent `signal` (§5–§7, D2), the pull back to `MU` and the market maker that quotes around its signal are
> gone. The fair price is a hidden random walk; informed house traders carry it into the book.

Milestone 1 of the [PRD](../PRDs/Trading%20playground%20PRD.md): matching engine, market sim, house
bots — all seeded. **Done when:** a match replays identically from its seed and tests pass.
All numbers are config defaults (tuned in M2). **[D#]** = decisions listed in §12.

## 1. Scope
- **In:** order book, matcher, step loop, market sim (fair price + signal), house bots, position
  limits, settlement, canonical log, determinism/replay tests. C++, single-threaded on the replay path.
- **Out (since shipped in M2/M3):** Python bridge, sandboxing, runner packaging, arena/scheduler, scoring,
  web — they bolted on without engine changes, as designed. Live to-dos: [/TODO.md](../TODO.md) only.

## 2. Determinism contract — the spine
- **Arithmetic:** integer price (ticks) / qty; fixed-point for the market model (scale = power of ten,
  round-half-even). **No floating point on the replay path** (top cause of cross-platform drift);
  FP only for reporting off the integer log.
- **RNG:** one vendored PRNG (PCG64/xoshiro) with our own distribution sampling — `std::*_distribution`
  is not portable across stdlibs. Master seed → named independent sub-streams via SplitMix64:

  | stream | use | | stream | use |
  |---|---|---|---|---|
  | `market` | fair-price evolution | | `match:shuffle` | per-step cross-agent order |
  | `signal:<id>` | per-agent signal noise | | `agent:<id>` | each agent's own randomness |

  Independence = a new draw in one subsystem never shifts another. Draw order within a stream is fixed.
- **Ordering:** ordered maps for price levels (no `unordered_*` feeding outcomes); agents polled in
  fixed `agent_id` order; actions shuffled with `match:shuffle`. No wall-clock/threads/uninit reads on
  the replay path. Agents must be deterministic given observation + their stream.
- **Replays identically :=** same `(engine_version, config, seed, agents)` → identical canonical-log
  hash. Stored in the header; CI checks it across Linux/macOS/Windows.

## 3. Domain model
```
Side=Buy|Sell   OrderType=Limit|Market
Price=int64(ticks)  Qty=int64(>0)  AgentId=int32  OrderId=int64  Seq=int64
Order{id,owner,side,type,px,qty_open,seq}   Trade{seq,px,qty,buyer,seller,maker,taker}
Level{px, FIFO<Order> resting}              // one per occupied price
```

## 4. Matching rules
- **Price-time priority:** best price, then ascending `Seq` (assigned when an order hits the matcher in
  its shuffled slot).
- **Limit:** crosses while within limit px; remainder posts, GTC (until filled/cancelled/match-end).
- **Market:** crosses at any price, **IOC** — remainder discarded + logged; never rests. **[D3]**
- **Cancel:** removes an owned resting order, else logged no-op. No modify (use cancel+replace).
- **Partial fills:** remainder keeps original `Seq`/priority.
- **Self-trade prevention:** incoming matching own resting → **cancel resting**, incoming continues
  (prevents wash volume the MM board counts). **[D4]**
- **Position limit ±L:** reject (logged) any order whose full fill could push
  `|position + open same-side qty| > L`. Reject, not clamp. **[D5]**
- **Cash:** no margin constraint in M1; position limit is the only risk control. Buy `cash-=px·qty`,
  sell `cash+=px·qty`. **Fees:** configurable maker/taker, default 0.
- Edges pinned by tests: empty book, market into empty book, crossed input, zero/neg qty, cancel of
  filled/unknown, limit touching best.

## 5. Step loop
Each of `num_steps` steps, in order:
1. Advance fair price (`market`).  2. Draw each agent's signal (`signal:<id>`).
3. Build observations — all agents see the **same** start-of-step book snapshot; only signal differs.
4. Poll agents (fixed `agent_id` order) for `Action`; per-step time/mem limits are contract (no-op in M1).
5. **Shuffle agents** (`match:shuffle`), then apply each agent's action list in its given order — fair
   cross-agent priority, intra-agent intent preserved. **[D6]**
6. Match: assign `Seq`/`OrderId`, position check, match, emit trades, update book/positions/cash.
7. Log end-of-step snapshot + trades + accepted/rejected actions.

**Settlement:** mark positions to `fair[T]`; `PnL = cash + position·fair[T]`; rank → finishing
position. Step-`t` fills are visible at `t+1`.

## 6. Market model (fixed-point)
```
fair[t]      = clamp(fair[t-1] + KAPPA·(MU - fair[t-1])/SCALE + shock[t], FMIN, FMAX)
signal[a][t] = fair[t] + noise(signal:<a>, SIGMA_SIGNAL)
```
`shock`/`noise` = zero-mean integer **sum-of-uniforms** (12 draws, recentered, scaled) — portable, no
transcendentals. Mean reversion keeps price in a band so MM stays viable and signals revert. Defaults
(illustrative): `MU=10000`, band `±2000`, `KAPPA≈0.01`, shock σ≈20, `SIGMA_SIGNAL≈50`. Fair price
hidden in-match, revealed in review. **[D1][D2][D7]**

## 7. Agent interface (plain serializable data — no engine pointers)
```cpp
struct Observation { int32 step, steps_remaining; BookSnapshot book;
  span<const Trade> recent_trades; Price signal; Qty position; int64 cash;
  span<const OpenOrder> own_orders; };
struct NewOrder { Side side; OrderType type; Price px; Qty qty; };
struct Action   { vector<NewOrder> orders; vector<OrderId> cancels; };
class  Agent    { virtual Action act(const Observation&, Rng&) = 0;
                  virtual void on_match_start(const MatchConfig&, AgentId){}
                  virtual void on_match_end(const MatchResult&){} };
```
No engine pointers → the Python bridge (shipped in M2) is just a serializer for these two structs; works
in-process (bots) or across a process boundary (sandboxed strategies) unchanged.

## 8. House bots
- **Quoting bot (MM):** two-sided quote around its own signal at `half_spread`/`quote_size`, refreshed
  each step (cancel+replace), skewed by inventory toward flat, respects `±L`. The baseline to beat.
- **Noise traders (several):** each step w.p. `p`, a random-side market/aggressive-limit order of
  random size (`agent:<id>`). Supply order flow.

## 9. Config & log
- **`MatchConfig`** (serializable, in every log header): seed, num_steps, tick, band, `MU/KAPPA/shockσ`,
  `SIGMA_SIGNAL`, position_limit, fees, recent_trades_K, bot roster.
- **Canonical log = deterministic JSONL, integers only, fixed key order.** Header line =
  engine_version + config + seed + expected `log_hash`; then one record/step: snapshot, trades,
  actions, `fair[t]` (review only). Integers serialize identically → hash the bytes for the replay
  check. Doubles as the research dataset; a binary format can come later for size.

## 10. Tests (the "done when")
- **Replay:** two runs/seed → identical hash; CI across OSes → identical hash.
- **Golden:** pinned hashes for fixed `(config,seed)`; any change fails loudly.
- **Book units:** priority, partial fills, cancels, market IOC, STP, limit rejection, all §4 edges.
- **Invariants:** positions sum to 0; cash zero-sum pre-settlement; book never crossed; no zero/neg rests.
- **Economic sanity:** an oracle (sees true fair) profits; MM doesn't blow up in a noise-only market.

## 11. Layout & build order
```
engine/{CMakeLists.txt, include/tp/, src/, tests/, apps/}   # C++20, CMake, dep-light; PRNG vendored; tests via FetchContent
```
1. Domain types, fixed-point, PRNG + SplitMix64 sub-streams (+tests).
2. Book + matcher: priority, partial fills, cancels, STP (+units).
3. Step loop + settlement (+invariants).  4. Market sim (+tests).  5. House bots (+sanity).
6. Canonical log + replay/golden test — closes "done when".  7. `run_match` CLI (config+seed → log).

## 12. Decisions & open questions
| id | decision | choice | alt / note |
|---|---|---|---|
| D1 | fair price | **mean-reverting (band)** | random walk · *product-shaping* |
| D2 | signal | **noisy obs of current fair** | leading/predictive · *product-shaping* |
| D3 | market-order remainder | IOC, discard | reject |
| D4 | self-trade | cancel resting | skip / cancel-newest |
| D5 | position-limit breach | reject | silent clamp |
| D6 | order shuffle | agent-granularity | per-order |
| D7 | fair price in review | revealed | never |
| — | Python bridge | **since shipped (M2)** | interface kept serializable |
| — | all §6/§8 numbers | illustrative | tune in M2 playtest |
